// mpt_shell_lan <scenario> [shell options]: an online start in two real processes over 127.0.0.1
// (ADR 0015, amendment for #183).
//
// The process that CTest starts is the host. It opens the room and starts itself again as the joining
// PC, so there are two shells, two real lobbies and two real clocks, and each boot blocks its main
// thread for as long as the scenario says. The host's exit code covers both.
//
//   boot3             host 0.5 s, peer 3 s: the host waits live, then the game plays
//   boot15            host 0.5 s, peer 15 s, longer than a link survives in silence (10 s)
//   boot15_host       by hand: the other way around, host 15 s, peer 0.5 s
//   boot15_no_helper, boot15_host_no_helper
//                     by hand: the same without ticking the room during the boot. They must fail
//                     The boots are unequal on purpose. Two PCs that block for the same time do not
//                     notice: each wakes to the other's waiting datagrams, and nobody saw the silence
//   cancel            the host cancels while the peer boots; the next start in the same room plays
//   give_up           during a boot the player drops it, stops it or starts an offline game: first the
//                     host, then the peer, in each of the three ways. Nobody gets a Go, everyone stays,
//                     and the seventh start in the same room plays
//   quit              the peer's window is closed while it boots: the host hears it right after the boot

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_timer.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../support/delegating_runtime.h"
#include "../support/lobby_pc.h"
#include "app.h"
#include "fake_title.h"
#include "online_boot.h"
#include "online_game.h"
#include "overlay.h"
#include "ui_host.h"

namespace {

namespace lb = mpt::net::lobby;
namespace ls = mpt::net::lockstep;
using mpt::shell::BootAnswer;
using mpt::shell::OnlineBootState;

constexpr std::uint64_t kSecondUs = 1'000'000;
constexpr std::uint64_t kGiveUpUs = 70 * kSecondUs;
constexpr std::uint64_t kFrames = 120;
constexpr int kLastAttempt = 7;  // give_up

std::uint64_t shell_now_us() { return SDL_GetTicksNS() / 1000; }

struct Script {
  std::string scenario;
  bool hosting = true;
  std::vector<std::string> child;  // the host: how to start the joining PC
  std::uint16_t port = 0;          // the joining PC: where the host is
  mpt::net::crypto::Key32 host_key{};
  mpt::net::crypto::KeyPair keys{};
  std::unique_ptr<mpt::test::LobbyPc> pc;
  int boots = 0;
  int attempts = 0;
  bool passed = false;
  bool failed = false;

  const char* who() const { return hosting ? "host" : "peer"; }
  void fail(const std::string& why) {
    std::fprintf(stderr, "lan shell: %s %s FAILED: %s\n", scenario.c_str(), who(), why.c_str());
    failed = true;
  }
  void say(const std::string& what) const { std::printf("lan shell: %s: %s\n", who(), what.c_str()); }

  std::uint32_t boot_ms() const {
    if (scenario == "boot3") return hosting ? 500 : 3'000;
    if (scenario == "cancel") return hosting || boots > 1 ? 300 : 2'000;
    if (scenario == "give_up") return 300;
    if (scenario == "quit") return hosting ? 300 : 1'500;
    const bool host_is_slow = scenario.starts_with("boot15_host");
    return hosting == host_is_slow ? 15'000 : 500;
  }
  // give_up: this PC gives up the current attempt.
  bool gives_up() const {
    return scenario == "give_up" && attempts < kLastAttempt && hosting == (attempts <= 3);
  }
  bool helper_idles() const { return scenario.ends_with("_no_helper"); }
};

void push_event(SDL_EventType type) {
  SDL_Event e{};
  e.type = type;
  (void)SDL_PushEvent(&e);
}

// Boots like a real title: it blocks the main thread. The player presses a key meanwhile.
class SlowRuntime final : public mpt::test::DelegatingRuntime {
 public:
  explicit SlowRuntime(std::shared_ptr<Script> script) : script_(std::move(script)) {}
  mpt::Result boot(const mpt::VerifiedDump& dump, const mpt::RuntimeConfig& config) override {
    ++script_->boots;
    const std::uint32_t ms = script_->boot_ms();
    script_->say("boots for " + std::to_string(ms) + " ms");
    SDL_Delay(ms);
    push_event(SDL_EVENT_KEY_DOWN);
    if (script_->scenario == "quit" && !script_->hosting) push_event(SDL_EVENT_QUIT);
    return inner_.boot(dump, config);
  }

 private:
  std::shared_ptr<Script> script_;
};

class LanLauncher final : public mpt::shell::IOverlay {
 public:
  LanLauncher(mpt::shell::UiHost host, std::shared_ptr<Script> script)
      : host_(std::move(host)), script_(std::move(script)), main_thread_(std::this_thread::get_id()) {
    if (script_->hosting) start_child();
  }
  ~LanLauncher() override {
    if (child_ == nullptr) return;
    (void)SDL_KillProcess(child_, true);  // only if it still runs
    SDL_DestroyProcess(child_);
  }

  bool hasFocus() const override { return !playing_; }
  // While booting_, this is what waited for the boot: the helper must be gone by now.
  bool handleEvent(const SDL_Event& e) override {
    if (e.type == SDL_EVENT_KEY_DOWN && booting_) {
      key_came_first_ = true;
      expect_no_helper("while events are handled");
      if (script_->gives_up()) give_up();
    }
    return true;
  }
  void render(SDL_Renderer*, int, int) override {
    if (host_.status().online_boot == OnlineBootState::booting) loading_frame_ = true;
  }

  void update(std::uint64_t) override {
    Script& s = *script_;
    const std::uint64_t now = shell_now_us();
    if (began_ == 0) began_ = now;
    if (!s.failed && now - began_ > kGiveUpUs) s.fail("timed out");
    if (s.failed) return host_.commands->requestQuit();
    if (leaving_) return leave_when_child_is_done();
    if (s.pc->in_room()) {
      s.pc->tick(now);
      return run_room(now);
    }
    run_game(now);
  }

 private:
  void start_child() {
    std::vector<const char*> args;
    for (const std::string& a : script_->child) args.push_back(a.c_str());
    args.push_back(nullptr);
    child_ = SDL_CreateProcess(args.data(), false);
    if (child_ == nullptr) script_->fail(std::string("the other process did not start: ") + SDL_GetError());
  }

  void give_up() {
    switch (script_->attempts % 3) {
      case 1:
        return host_.drop_online_boot();
      case 2:
        return host_.commands->requestStop();
      default: {
        mpt::shell::StartRequest request;
        request.dump = mpt::test::fake_shell_dump();
        request.seed = 11;
        host_.commands->requestStart(request);
      }
    }
  }

  void run_room(std::uint64_t now) {
    Script& s = *script_;
    mpt::test::LobbyPc& pc = *s.pc;
    if (host_.status().start_failures != 0) return s.fail("a start failed: " + host_.status().last_error);
    if (host_.status().running) played_offline_ = true;
    switch (pc.phase()) {
      case lb::LobbyPhase::joining:
        return;
      case lb::LobbyPhase::closed:
        return s.fail("the room closed");
      case lb::LobbyPhase::lobby:
        if (host_.status().online_boot != OnlineBootState::none) {
          // Cancelled, or the other PC went away, after our boot.
          host_.drop_online_boot();
          if (host_.status().online_boot != OnlineBootState::none) return s.fail("the Session is still there");
        }
        if (pc.peer) {
          if (!ready_ && pc.peer->offerHash()) ready_ = pc.peer->setReady(true);
          return;
        }
        if (s.scenario == "quit" && started_at_ != 0) {
          if (!pc.host->peers().empty()) return s.fail("the attempt ended, but the peer is still here");
          if (pc.host->startProblem()) return s.fail("the peer did not just leave");
          if (now - started_at_ > 6 * kSecondUs) return s.fail("the peer's goodbye came late");
          return finish();
        }
        if (pc.host->peers().size() == 1 && pc.host->isReady(pc.host->peers()[0])) {
          if (s.scenario == "give_up" && s.attempts > 0) {
            const auto problem = pc.host->startProblem();
            if (problem.has_value() != (s.attempts > 3)) return s.fail("the host was told the wrong thing");
          }
          if (!pc.host->start()) return s.fail("no start");
          started_at_ = now;
        }
        return;
      case lb::LobbyPhase::starting:
        ready_ = false;
        if (const auto p = pc.pending()) {
          if (host_.status().online_boot == OnlineBootState::none) ask_boot(*p);
          return;
        }
        if (pc.host && s.scenario == "cancel" && s.boots == 1 && now - started_at_ > kSecondUs) {
          if (pc.host->notLoaded().empty()) return s.fail("the peer should still boot");
          if (!pc.host->cancelStart()) s.fail("no cancel");
        }
        return;
      case lb::LobbyPhase::started:
        return hand_over(now);
    }
  }

  void ask_boot(const lb::PendingStart& p) {
    Script& s = *script_;
    auto boot = std::make_unique<mpt::shell::OnlineBoot>();
    boot->start_id = booted_id_ = p.start_id;
    boot->config = mpt::test::LobbyPc::config_for(p);
    const bool idle = s.helper_idles();
    boot->tick_room = [this, idle](std::uint64_t now) {
      ++helper_ticks_;
      if (std::this_thread::get_id() == main_thread_) on_main_ = true;
      if (!idle) script_->pc->tick(now);
    };
    boot->done = [this](const mpt::shell::OnlineBootResult& r) { boot_done(r); };
    ++s.attempts;
    booting_ = true;
    key_came_first_ = false;
    loading_frame_ = false;
    host_.boot_online(std::move(boot));
  }

  void boot_done(const mpt::shell::OnlineBootResult& r) {
    Script& s = *script_;
    expect_no_helper("when the boot is done");
    booting_ = false;
    if (!key_came_first_) s.fail("the room was looked at before the events that waited");
    if (!loading_frame_) s.fail("no frame was drawn before the boot");
    if (on_main_) s.fail("the main thread ticked the room during the boot");
    if (helper_ticks_ == 0) s.fail("nobody ticked the room");
    const BootAnswer answer = s.pc->answer(r, shell_now_us());
    if (s.scenario == "quit" && !s.hosting) {
      if (!r.quit || answer != BootAnswer::left) return s.fail("the closed window was not noticed");
      s.passed = true;  // and the shell ends by itself
      return;
    }
    if (r.quit) return s.fail("nobody closed the window");
    if (s.gives_up()) {
      if (!r.given_up || r.booted || answer != BootAnswer::given_up) return s.fail("giving up was not noticed");
      if (host_.status().online_boot != OnlineBootState::none) return s.fail("the Session outlived giving up");
      return;
    }
    if (r.given_up) return s.fail("nobody gave up");
    if (answer != BootAnswer::booted) host_.drop_online_boot();
    // The other PC's giving up can be here already, or not.
    if (s.scenario == "give_up" && s.attempts < kLastAttempt && answer == BootAnswer::over) return;
    const bool cancelled = s.scenario == "cancel" && !s.hosting && s.boots == 1;
    if (cancelled ? answer != BootAnswer::over : answer != BootAnswer::booted) {
      return s.fail("the boot ended with answer " + std::to_string(static_cast<int>(answer)) + " " + r.error + r.room_error);
    }
    if (s.pc->phase() == lb::LobbyPhase::started) hand_over(shell_now_us());  // the host's Go
  }

  // Samples the helper's count twice: it must stand still.
  void expect_no_helper(const char* when) {
    const int before = helper_ticks_;
    SDL_Delay(50);
    if (helper_ticks_ != before) script_->fail(std::string("the helper still ticks ") + when);
  }

  void hand_over(std::uint64_t now) {
    if (script_->scenario == "give_up" && (script_->attempts != kLastAttempt || !played_offline_)) {
      return script_->fail("a Go in attempt " + std::to_string(script_->attempts));
    }
    auto parts = std::make_unique<mpt::shell::OnlineParts>(script_->pc->hand_over());
    go_at_ = now;
    playing_ = true;
    host_.start_online(booted_id_, std::move(parts));
  }

  void run_game(std::uint64_t now) {
    Script& s = *script_;
    const mpt::shell::SessionStatus status = host_.status();
    if (status.start_failures != 0) return s.fail("start failed: " + status.last_error);
    const mpt::shell::OnlineGame* game = host_.online_game();
    if (!game) return;
    const ls::DriverStats& stats = game->host() ? game->host()->stats() : game->peer()->stats();
    const ls::SessionState state = game->host() ? game->host()->state() : game->peer()->state();
    if (stats.stepped > 0 && !first_frame_) {
      first_frame_ = true;
      s.say("first frame " + std::to_string((now - go_at_) / 1000) + " ms after Go");
      if (now - go_at_ > kSecondUs) return s.fail("the first frame came late");
    }
    if (game->host()) {
      if (state != ls::SessionState::running) return s.fail("the game paused or ended");
      if (stats.stepped < kFrames) return;
      host_.commands->requestStop();
      return finish();
    }
    if (state == ls::SessionState::paused) return s.fail("the game paused");
    if (state != ls::SessionState::ended) return;
    if (game->peer()->endReason() != ls::EndReason::host_ended) return s.fail("the game ended for a wrong reason");
    if (stats.stepped < kFrames / 2) return s.fail("too few frames");
    finish();
  }

  void finish() { leaving_ = true; }
  void leave_when_child_is_done() {
    if (child_ != nullptr) {
      int code = 0;
      if (!SDL_WaitProcess(child_, false, &code)) return;
      SDL_DestroyProcess(child_);
      child_ = nullptr;
      if (code != 0) script_->fail("the other process ended with " + std::to_string(code));
    }
    script_->passed = !script_->failed;
    host_.commands->requestQuit();
  }

  mpt::shell::UiHost host_;
  std::shared_ptr<Script> script_;
  std::thread::id main_thread_;
  SDL_Process* child_ = nullptr;
  std::atomic<int> helper_ticks_ = 0;
  std::atomic<bool> on_main_ = false;
  std::uint16_t booted_id_ = 0;  // the attempt of the latest boot
  bool booting_ = false;
  bool key_came_first_ = false;
  bool loading_frame_ = false;
  bool ready_ = false;
  bool playing_ = false;
  bool first_frame_ = false;
  bool leaving_ = false;
  bool played_offline_ = false;  // give_up
  std::uint64_t began_ = 0;
  std::uint64_t started_at_ = 0;
  std::uint64_t go_at_ = 0;
};

std::string to_hex(const mpt::net::crypto::Key32& key) {
  std::string out;
  for (const std::uint8_t b : key) {
    char two[3];
    std::snprintf(two, sizeof two, "%02x", static_cast<unsigned>(b));
    out += two;
  }
  return out;
}

bool from_hex(const std::string& text, mpt::net::crypto::Key32& key) {
  if (text.size() != key.size() * 2) return false;
  for (std::size_t i = 0; i < key.size(); ++i) {
    key[i] = static_cast<std::uint8_t>(std::strtoul(text.substr(i * 2, 2).c_str(), nullptr, 16));
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  SDL_SetMainReady();
  if (argc < 2 || !mpt::net::crypto::initialize()) return 2;
  auto script = std::make_shared<Script>();
  script->scenario = argv[1];
  int first_option = 2;
  // The joining PC: <scenario> --join <port> <key> [shell options]
  if (argc >= 5 && std::string(argv[2]) == "--join") {
    script->hosting = false;
    script->port = static_cast<std::uint16_t>(std::strtoul(argv[3], nullptr, 10));
    if (!from_hex(argv[4], script->host_key)) return 2;
    first_option = 5;
  }
  std::vector<char*> args = {argv[0]};
  for (int i = first_option; i < argc; ++i) args.push_back(argv[i]);
  std::string message;
  int exit_code = 0;
  const auto options = mpt::shell::parse_args(static_cast<int>(args.size()), args.data(), message, exit_code);
  if (!options || !options->user_dir) {
    std::fprintf(stderr, "%s\nlan shell: --user-dir is needed\n", message.c_str());
    return 2;
  }

  std::string error;
  std::shared_ptr<mpt::net::UdpSocket> socket = mpt::net::UdpSocket::openLoopback(&error);
  if (!socket) {
    std::fprintf(stderr, "lan shell: %s\n", error.c_str());
    return 1;
  }
  script->pc = std::make_unique<mpt::test::LobbyPc>(socket);
  if (script->hosting) {
    script->keys = mpt::net::crypto::generateKeyPair();
    script->pc->open_room(script->keys, 0x1234);
    script->child = {argv[0], script->scenario, "--join", std::to_string(socket->localPort()),
                     to_hex(script->keys.public_key), "--user-dir", (*options->user_dir / "peer").string()};
  }

  mpt::shell::ShellTitle title = mpt::test::fake_shell_title();
  title.runtime = [script] { return std::make_unique<SlowRuntime>(script); };
  title.adapter = [](mpt::ITitleRuntime& runtime) -> std::unique_ptr<mpt::ITitleAdapter> {
    const auto* slow = dynamic_cast<const SlowRuntime*>(&runtime);
    return slow ? std::make_unique<mpt::test::FakeAdapter>(slow->inner()) : nullptr;
  };

  const int code = mpt::shell::run(*options, mpt::shell::ShellTitles{title}, [script](const mpt::shell::UiHost& host) {
    if (!script->hosting) {
      mpt::net::NetAddress to;
      to.family = mpt::net::NetAddress::Family::ipv4;
      to.ip[0] = 127;
      to.ip[3] = 1;
      to.port = script->port;
      script->pc->join(to, script->host_key, shell_now_us());
    }
    return std::unique_ptr<mpt::shell::IOverlay>(std::make_unique<LanLauncher>(host, script));
  });
  if (script->failed) return 1;
  if (code != 0 || !script->passed) {
    std::fprintf(stderr, "lan shell: %s %s did not finish, the shell exited with %d\n", script->scenario.c_str(),
                 script->who(), code);
    return 1;
  }
  std::printf("lan shell: %s %s OK\n", script->scenario.c_str(), script->who());
  return 0;
}
