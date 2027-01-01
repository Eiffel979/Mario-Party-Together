// mpt_shell_online <scenario> [shell options]: online games in the real shell loop.
//
// The overlay stands in for the launcher from a start attempt on: it lets the shell boot, gives it one
// side of a simulated room (support/online_room.h) and plays the other side in update(). The lobby
// itself is left out: lan_shell_main.cpp has it. The simulator follows
// the shell's clock. The other PC must always hear at once how the game ended; its 10 s timeout
// would mean the shell went away without a word.
//
//   menu          an open menu does not stop the game; requestStop ends it for the other PC
//   peer          the shell is the joining PC; requestStop leaves, and the host notices
//   fail          the title does not boot
//   stale         the start is for another attempt than the boot: refused, and the other PC is told
//                 The Session booted for the right one still waits
//   dropped       the same after drop_online_boot: no Session is left
//   late          the start comes when an offline game runs: refused, and that game goes on
//   unqueued      drop_online_boot before the boot has begun: nothing boots and `done` is not called
//   again         an event that waited for the boot asks for another one: the first is given up
//   offline       an offline start while the booted Session waits for the others takes its place
//   reboot        boot_online during a game: the goodbye is out before the next boot
//   replace       an offline session replaces the game: the goodbye is out before that title boots,
//                 and the new session has sound (checked by CTest on --stats)
//   twice         a second start replaces one that is still queued
//   quit          the application quits during the game
//   quit_pending  the application quits while the start is still queued
//   freeze        by hand, with --stats: the other PC stands still for 500 ms. One underrun event is
//                 right; many mean that the sound queue was not refilled
//   waits         by hand, with --stats: 14 waits spread over 25 s, more than the sound queue holds.
//                 0 audio-refills is right (#201), on a PC with nothing else to do. Underrun events
//                 alone do not tell: a queue that is exactly empty at a push is refilled without one

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../support/audible_runtime.h"
#include "../support/online_room.h"
#include "app.h"
#include "fake_title.h"
#include "online_boot.h"
#include "overlay.h"
#include "ui_host.h"

namespace {

namespace ls = mpt::net::lockstep;
using mpt::test::OnlineRoom;

constexpr std::uint64_t kSecondUs = 1'000'000;
constexpr std::uint64_t kStepUs = 5'000;
constexpr std::uint64_t kSoonUs = 3 * kSecondUs;     // far below the 10 s of a lost connection
constexpr std::uint64_t kGiveUpUs = 60 * kSecondUs;  // the whole run

std::uint64_t shell_now_us() { return SDL_GetTicksNS() / 1000; }

ls::Pads no_input(std::uint64_t) { return {}; }

// The other PC: its driver, and the simulated time.
struct OtherPc {
  explicit OtherPc(bool shell_is_peer) : room("lan", shell_now_us(), 1'000) {
    if (!room.ready()) return;
    if (shell_is_peer) {
      host = room.host_driver(no_input);
    } else {
      peer = room.peer_driver(no_input);
    }
  }
  void advance_to(std::uint64_t t) {
    while (room.sim.now() < t) {
      room.sim.advanceBy(std::min(kStepUs, t - room.sim.now()));
      if (host) host->tick(room.sim.now());
      if (peer) peer->tick(room.sim.now());
    }
  }
  std::size_t frames() const { return room.other.frames.size(); }
  // The shell's PC is gone, as far as this one knows.
  bool alone() const {
    return host ? host->state() != ls::SessionState::running : peer->state() == ls::SessionState::ended;
  }

  OnlineRoom room;
  std::unique_ptr<ls::HostDriver> host;
  std::unique_ptr<ls::PeerDriver> peer;
};

// Counts itself, so that two Sessions at a time are noticed.
class CountedRuntime final : public mpt::test::AudibleRuntime {
 public:
  explicit CountedRuntime(int& count) : count_(count) { ++count_; }
  ~CountedRuntime() override { --count_; }

 private:
  int& count_;
};

// Everything outlives the shell, so that the end can be checked after it has quit.
struct Script {
  std::string scenario;
  std::unique_ptr<OtherPc> other;
  std::unique_ptr<OtherPc> second;  // twice
  std::uint64_t goodbye_at = 0;     // when the shell was told to stop, in simulated time
  bool told_before_boot = false;    // replace, reboot
  int boots = 0;
  int sessions = 0;          // runtimes that exist now
  int sessions_at_boot = 0;  // the most that existed when another one was made
  bool failed = false;

  void fail(const std::string& why) {
    std::fprintf(stderr, "online shell: %s FAILED: %s\n", scenario.c_str(), why.c_str());
    failed = true;
  }

  // The other PC hears of the end within kSoonUs, and for the right reason.
  void expect_told(OtherPc& pc, ls::EndReason reason) {
    pc.advance_to(goodbye_at + kSoonUs);
    if (!pc.alone()) return fail("the other PC was not told");
    if (pc.peer && pc.peer->endReason() != reason) fail("the other PC was told a wrong reason");
  }
};

constexpr std::uint16_t kStartId = 7;
constexpr std::uint16_t kOtherStartId = 8;

std::unique_ptr<mpt::shell::OnlineParts> parts_of(OtherPc& pc) {
  return std::make_unique<mpt::shell::OnlineParts>(pc.host ? pc.room.peer_parts() : pc.room.host_parts());
}

class OnlineLauncher final : public mpt::shell::IOverlay {
 public:
  OnlineLauncher(mpt::shell::UiHost host, std::shared_ptr<Script> script)
      : host_(std::move(host)), script_(std::move(script)) {}

  bool hasFocus() const override { return focus_ || script_->scenario == "again"; }
  bool handleEvent(const SDL_Event& e) override {
    if (script_->scenario != "again" || e.type != SDL_EVENT_KEY_DOWN) return false;
    host_.boot_online(boot());
    return true;
  }
  void render(SDL_Renderer*, int, int) override {}

  void update(std::uint64_t) override {
    const std::uint64_t now = shell_now_us();
    if (began_ == 0) began_ = now;
    if (script_->failed || now - began_ > kGiveUpUs) {
      if (!script_->failed) script_->fail("timed out in step " + std::to_string(step_));
      host_.commands->requestQuit();
      return;
    }
    // The handshake ran ahead of the clock by some milliseconds.
    for (OtherPc* pc : {script_->other.get(), script_->second.get()}) {
      if (pc == nullptr) continue;
      if (pc->room.sim.now() > now) return;
      if (now < frozen_until_ || waits() < wanted_waits_) break;
      pc->advance_to(now);
    }
    run(now);
  }

 private:
  // Ticks on which the shell's game waited for a frame.
  std::uint64_t waits() const {
    const mpt::shell::OnlineGame* game = host_.online_game();
    return game && game->host() ? game->host()->stats().wait_ticks : 0;
  }
  void next() { ++step_; }
  void quit() {
    host_.commands->requestQuit();
    step_ = 100;
  }

  void run(std::uint64_t now) {
    Script& s = *script_;
    OtherPc& other = *s.other;
    const mpt::shell::SessionStatus status = host_.status();
    switch (step_) {
      case 0:
        if (s.scenario == "late") {
          start_offline();
          step_ = 30;
          return;
        }
        host_.boot_online(boot());
        if (host_.status().online_boot != mpt::shell::OnlineBootState::booting) return s.fail("not booting");
        if (s.scenario == "unqueued") {
          host_.drop_online_boot();
          if (host_.status().online_boot != mpt::shell::OnlineBootState::none) return s.fail("still queued");
          abandon(other, now);
          step_ = 40;
          return;
        }
        return next();
      case 1: {
        if (!result_) return;
        if (s.scenario == "again" && s.boots == 1) {
          if (!result_->given_up || result_->booted) return s.fail("the first boot was not given up");
          if (status.online_boot != mpt::shell::OnlineBootState::booting) return s.fail("no second boot");
          result_.reset();
          return;
        }
        s.goodbye_at = now;  // for the scenarios that never play
        auto parts = parts_of(other);
        if (s.scenario == "fail") {
          if (result_->booted || result_->error.empty()) return s.fail("it booted");
          if (result_->given_up) return s.fail("a failed boot counts as given up");
          mpt::shell::OnlineGame::abandon(*parts, now);
          step_ = 20;
          return;
        }
        if (!result_->booted) return s.fail("boot failed: " + result_->error);
        if (status.running || status.online_boot != mpt::shell::OnlineBootState::waiting) return s.fail("not waiting");
        if (s.scenario == "dropped") {
          host_.drop_online_boot();
          if (host_.status().online_boot != mpt::shell::OnlineBootState::none) return s.fail("still booted");
        }
        if (s.scenario == "again") {
          if (result_->given_up || s.sessions_at_boot != 0) return s.fail("the first Session was left");
          mpt::shell::OnlineGame::abandon(*parts, now);
          return quit();
        }
        if (s.scenario == "offline") {
          start_offline();
          mpt::shell::OnlineGame::abandon(*parts, now);
          step_ = 50;
          return;
        }
        host_.start_online(s.scenario == "stale" ? kOtherStartId : kStartId, std::move(parts));
        if (s.scenario == "twice") host_.start_online(kStartId, parts_of(*s.second));
        if (s.scenario == "quit_pending") return quit();
        step_ = 20;
        return;
      }
      case 20:
        if (s.scenario == "fail" || s.scenario == "stale" || s.scenario == "dropped") {
          if (status.start_failures == 0) return;
          const bool waits = status.online_boot == mpt::shell::OnlineBootState::waiting;
          if (waits != (s.scenario == "stale")) s.fail(waits ? "a Session is left" : "the Session is gone");
          if (status.running || status.last_error.empty()) s.fail("the failed start was not reported");
          return quit();
        }
        if (status.start_failures != 0) return s.fail("start failed: " + status.last_error);
        if (s.scenario == "twice") {
          if (s.second->frames() < 30) return;
          s.expect_told(other, ls::EndReason::host_lost);
          return quit();
        }
        if (other.frames() < 60) return;
        if (!host_.online_game()) return s.fail("no online game");
        focus_ = s.scenario == "menu";
        if (s.scenario == "freeze") frozen_until_ = now + kSecondUs / 2;
        frames_ = other.frames();
        if (s.scenario == "waits") {
          step_ = 10;
          return;
        }
        step_ = 2;
        return;
      case 2:
        // One more second of play, in "menu" with the menu open. An offline game would stand still.
        if (other.frames() < frames_ + (s.scenario == "freeze" ? 300 : 60)) return;
        focus_ = false;
        s.goodbye_at = now;
        if (s.scenario == "quit") return quit();
        if (s.scenario == "replace") {
          start_offline();
        } else if (s.scenario == "reboot") {
          result_.reset();
          host_.boot_online(boot());
          step_ = 60;
          return;
        } else {
          host_.commands->requestStop();
        }
        return next();
      case 3:
        if (s.scenario == "replace") {
          if (!status.running || host_.online_game()) return;
          if (now < s.goodbye_at + 3 * kSecondUs) return;  // the new session plays, with sound
          return quit();
        }
        if (status.running) return;
        if (!other.alone()) return;  // the shell ticks the game until the other PC knows
        return quit();
      case 10:  // waits: the other PC stands still until the shell has waited twice more
        if (now < next_wait_) return;
        if (rounds_ == 7) {
          std::printf("online shell: the shell waited %llu times\n", static_cast<unsigned long long>(waits()));
          wanted_waits_ = 0;  // the other PC goes on, so that it hears the goodbye
          s.goodbye_at = now;
          host_.commands->requestStop();
          step_ = 3;
          return;
        }
        ++rounds_;
        wanted_waits_ = waits() + 2;
        next_wait_ = now + 7 * kSecondUs / 2;
        return;
      case 30:  // late
        if (!status.running) return;
        s.goodbye_at = now;
        host_.start_online(kOtherStartId, parts_of(other));
        return next();
      case 31:
        if (status.start_failures == 0) return;
        if (!status.running) return s.fail("the offline game was ended");
        if (s.boots != 1 || status.last_error.empty()) return s.fail("the late start was not just refused");
        return quit();
      case 40:  // unqueued
        if (++updates_ < 20) return;
        if (result_ || s.boots != 0) return s.fail("it booted");
        if (status.start_failures != 0) return s.fail("a dropped boot counts as failed");
        return quit();
      case 50:  // offline
        if (status.start_failures != 0) return s.fail("start failed: " + status.last_error);
        if (!status.running) return;
        if (status.online_boot != mpt::shell::OnlineBootState::none) return s.fail("the booted Session is left");
        if (s.sessions_at_boot != 0) return s.fail("two Sessions of one title");
        return quit();
      case 60:  // reboot
        if (status.start_failures != 0) return s.fail("boot failed: " + status.last_error);
        if (!result_) return;
        if (!result_->booted) return s.fail("no second boot");
        if (status.running || host_.online_game()) return s.fail("the old game still runs");
        if (status.online_boot != mpt::shell::OnlineBootState::waiting) return s.fail("not waiting");
        if (s.sessions_at_boot != 0) return s.fail("two Sessions of one title");
        return quit();
      default:
        return;
    }
  }

  void start_offline() {
    mpt::shell::StartRequest request;
    request.dump = mpt::test::fake_shell_dump();
    request.seed = 11;
    host_.commands->requestStart(request);
  }
  // This room's game never starts.
  void abandon(OtherPc& other, std::uint64_t now) {
    script_->goodbye_at = now;
    mpt::shell::OnlineGame::abandon(*parts_of(other), now);
  }

  std::unique_ptr<mpt::shell::OnlineBoot> boot() {
    auto out = std::make_unique<mpt::shell::OnlineBoot>();
    out->start_id = kStartId;
    out->config.dump = mpt::test::fake_shell_dump();
    out->config.runtime.seed = mpt::test::kRoomSeed;
    // FakeRuntime refuses to boot with save media of an unknown format.
    if (script_->scenario == "fail") out->config.runtime.save_media = mpt::SaveMedia{99, {}};
    out->tick_room = [](std::uint64_t) {};  // no lobby here
    out->done = [this](const mpt::shell::OnlineBootResult& r) { result_ = r; };
    return out;
  }

  mpt::shell::UiHost host_;
  std::shared_ptr<Script> script_;
  std::optional<mpt::shell::OnlineBootResult> result_;
  int step_ = 0;
  bool focus_ = false;
  std::size_t frames_ = 0;
  std::uint64_t began_ = 0;
  std::uint64_t frozen_until_ = 0;  // freeze
  std::uint64_t wanted_waits_ = 0;  // waits
  std::uint64_t next_wait_ = 0;
  int rounds_ = 0;
  int updates_ = 0;  // unqueued
};

}  // namespace

int main(int argc, char** argv) {
  SDL_SetMainReady();
  if (argc < 2) return 2;
  auto script = std::make_shared<Script>();
  script->scenario = argv[1];
  argv[1] = argv[0];

  std::string message;
  int exit_code = 0;
  const auto options = mpt::shell::parse_args(argc - 1, argv + 1, message, exit_code);
  if (!options) {
    std::fputs(message.c_str(), stderr);
    return 2;
  }

  mpt::shell::ShellTitle title = mpt::test::fake_shell_title();
  title.runtime = [script]() -> std::unique_ptr<mpt::ITitleRuntime> {
    if (script->scenario == "again" && script->boots == 0) {
      SDL_Event e{};
      e.type = SDL_EVENT_KEY_DOWN;
      (void)SDL_PushEvent(&e);
    }
    script->sessions_at_boot = std::max(script->sessions_at_boot, script->sessions);
    if (++script->boots == 2 && (script->scenario == "replace" || script->scenario == "reboot")) {
      // A real title can boot for longer than the others wait: what they get, they got before this.
      script->other->advance_to(script->other->room.sim.now() + kSecondUs);
      script->told_before_boot = script->other->alone();
    }
    return std::make_unique<CountedRuntime>(script->sessions);
  };
  title.adapter = [](mpt::ITitleRuntime& runtime) -> std::unique_ptr<mpt::ITitleAdapter> {
    const auto* audible = dynamic_cast<const mpt::test::AudibleRuntime*>(&runtime);
    if (!audible) return nullptr;
    return std::make_unique<mpt::test::FakeAdapter>(audible->inner());
  };

  const int code = mpt::shell::run(
      *options, mpt::shell::ShellTitles{title}, [script](const mpt::shell::UiHost& host) {
        script->other = std::make_unique<OtherPc>(script->scenario == "peer");
        if (script->scenario == "twice") script->second = std::make_unique<OtherPc>(false);
        if (!script->other->room.ready()) script->fail("the simulated room did not connect");
        return std::unique_ptr<mpt::shell::IOverlay>(std::make_unique<OnlineLauncher>(host, script));
      });

  if (!script->failed) {
    const bool never_played =
        script->scenario == "fail" || script->scenario == "stale" || script->scenario == "dropped" ||
        script->scenario == "late" || script->scenario == "again" || script->scenario == "unqueued" ||
        script->scenario == "offline" ||
        script->scenario == "twice" || script->scenario == "quit_pending";
    script->expect_told(*script->other, never_played ? ls::EndReason::host_lost : ls::EndReason::host_ended);
    if ((script->scenario == "replace" || script->scenario == "reboot") && !script->told_before_boot) {
      script->fail("the goodbye waited for the boot");
    }
  }
  if (script->failed) return 1;
  if (code != 0 && script->scenario != "fail") {
    std::fprintf(stderr, "online shell: the shell exited with %d\n", code);
    return 1;
  }
  std::printf("online shell: %s OK\n", script->scenario.c_str());
  return 0;
}
