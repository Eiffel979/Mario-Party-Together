// mpt_shell_fake: the real shell (mpt_shell_app) with FakeRuntime registered as mp4
// instead of the generated registration. Headless smoke tests drive it (P1-06).

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "app.h"
#include "fake_title.h"

#if !defined(MPT_SHELL_FAKE_UNLOCK) && !defined(MPT_SHELL_FAKE_PARTY)
#include <SDL3/SDL_timer.h>

#include <cstring>
#include <vector>

#include "../support/delegating_runtime.h"
#include "overlay.h"
#include "ui_host.h"

namespace {

// P1-24 manual checks of shell --stats (docs/phases/phase-1.md, P1-24). Test-driver
// only: the stall and the pause happen here, in an overlay's update() between the step
// and present(), never in FakeRuntime::stepFrame, so the session and its replay are the
// same with or without them.
struct TestDriverFlags {
  bool audio = false;                       // --test-audio
  std::optional<std::uint64_t> stall_at;    // --test-stall-frame N: sleep 200 ms once
  std::optional<std::uint64_t> pause_at;    // --test-pause-at N
  std::uint64_t pause_ms = 3000;            // --test-pause-ms M
  bool any() const { return audio || stall_at || pause_at; }
};

constexpr std::uint32_t kStallMs = 200;

// FakeRuntime has no audio. With --test-audio, each frame produces one frame's worth of
// silent 48 kHz stereo samples, so the shell opens a device and E7's underrun counter has
// something to watch. Audio is presentation only (ADR 0003 rule 4): no state changes.
class AudibleRuntime final : public mpt::test::DelegatingRuntime {
 public:
  mpt::AudioChunk audio() override {
    const mpt::FrameRate rate = inner_.frameRate();
    const std::size_t frames = rate.numerator ? 48000ull * rate.denominator / rate.numerator : 800;
    samples_.assign(frames * 2, 0);
    return mpt::AudioChunk{48000, 2, samples_};
  }

 private:
  std::vector<std::int16_t> samples_;
};

// Counts the presented frames while a session runs unpaused, stalls the loop once and
// pauses through IShellCommands as the overlay's pause menu would.
class TestDriver final : public mpt::shell::IOverlay {
 public:
  TestDriver(mpt::shell::UiHost host, TestDriverFlags flags) : host_(std::move(host)), flags_(flags) {}

  bool hasFocus() const override { return false; }
  bool handleEvent(const SDL_Event&) override { return false; }
  void render(SDL_Renderer*, int, int) override {}

  void update(std::uint64_t now_ns) override {
    const mpt::shell::SessionStatus s = host_.status();
    if (paused_since_) {
      if (now_ns - *paused_since_ >= flags_.pause_ms * 1'000'000ull) {
        host_.commands->requestResume();
        paused_since_.reset();
        std::printf("test-driver: resumed\n");
      }
      return;
    }
    if (!s.running || s.paused) return;
    ++frames_;
    if (flags_.stall_at && frames_ == *flags_.stall_at) {
      std::printf("test-driver: stalling %u ms\n", kStallMs);
      SDL_Delay(kStallMs);
    }
    if (flags_.pause_at && frames_ == *flags_.pause_at) {
      host_.commands->requestPause();
      paused_since_ = now_ns;
      std::printf("test-driver: paused for %llu ms\n", static_cast<unsigned long long>(flags_.pause_ms));
    }
  }

 private:
  mpt::shell::UiHost host_;
  TestDriverFlags flags_;
  std::uint64_t frames_ = 0;
  std::optional<std::uint64_t> paused_since_;
};

bool parse_count(const char* text, std::uint64_t& out) {
  char* end = nullptr;
  out = std::strtoull(text, &end, 10);
  return end && *end == '\0' && end != text;
}

// Removes the test-driver flags from argv, so parse_args sees only shell options.
bool take_test_driver_flags(int& argc, char** argv, TestDriverFlags& flags) {
  int out = 1;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const bool has_value = i + 1 < argc;
    std::uint64_t n = 0;
    if (arg == "--test-audio") {
      flags.audio = true;
    } else if (arg == "--test-stall-frame" && has_value && parse_count(argv[i + 1], n)) {
      flags.stall_at = n;
      ++i;
    } else if (arg == "--test-pause-at" && has_value && parse_count(argv[i + 1], n)) {
      flags.pause_at = n;
      ++i;
    } else if (arg == "--test-pause-ms" && has_value && parse_count(argv[i + 1], n)) {
      flags.pause_ms = n;
      ++i;
    } else if (arg.starts_with("--test-") && arg != "--test-unlock-all") {
      std::fprintf(stderr, "test driver: bad option %s\n", argv[i]);
      return false;
    } else {
      argv[out++] = argv[i];
    }
  }
  argc = out;
  return true;
}

}  // namespace
#endif

#ifdef MPT_SHELL_FAKE_UNLOCK
#include "mpt/core/party.h"
#include "overlay.h"
#include "ui_host.h"

namespace {

// mpt_shell_fake_unlock's stand-in for the launcher (ADR 0008, "Test-only unlock-all\n// sessions"): it starts the fake party through IShellCommands::requestStart, as the real
// launcher does, stops it once the party is finished, prints what SessionStatus says and
// quits. The shell creates it only for a windowed run (not --headless), so --title runs of
// the same executable never see it. It never takes focus, so the session steps.
class ScriptedLauncher final : public mpt::shell::IOverlay {
 public:
  explicit ScriptedLauncher(mpt::shell::UiHost host) : host_(std::move(host)) {}

  bool hasFocus() const override { return false; }
  bool handleEvent(const SDL_Event&) override { return false; }
  void render(SDL_Renderer*, int, int) override {}

  void update(std::uint64_t) override {
    const mpt::shell::SessionStatus s = host_.status();
    if (s.start_failures > 0 && step_ != Step::done) {
      std::printf("launcher: start failed: %s\n", s.last_error.c_str());
      quit();
      return;
    }
    switch (step_) {
      case Step::start: {
        mpt::shell::StartRequest request;
        request.dump = mpt::test::fake_shell_dump();
        request.seed = 11;
        host_.commands->requestStart(request);
        step_ = Step::wait_finished;
        break;
      }
      case Step::wait_finished:
        if (s.running && s.phase == mpt::PartyPhase::finished) {
          host_.commands->requestStop();
          step_ = Step::wait_stopped;
        }
        break;
      case Step::wait_stopped:
        if (!s.running) {
          std::printf("launcher: stopped, phase %s, turn %d/%d, replay <%s>\n",
                      s.phase == mpt::PartyPhase::finished ? "finished" : "not finished", static_cast<int>(s.turn),
                      static_cast<int>(s.max_turns), s.replay_path.generic_string().c_str());
          quit();
        }
        break;
      case Step::done:
        break;
    }
  }

 private:
  enum class Step { start, wait_finished, wait_stopped, done };

  void quit() {
    step_ = Step::done;
    host_.commands->requestQuit();
  }

  mpt::shell::UiHost host_;
  Step step_ = Step::start;
};

}  // namespace
#endif

int main(int argc, char** argv) {
  SDL_SetMainReady();
#if !defined(MPT_SHELL_FAKE_UNLOCK) && !defined(MPT_SHELL_FAKE_PARTY)
  TestDriverFlags driver;
  if (!take_test_driver_flags(argc, argv, driver)) return 2;
#endif
  std::string message;
  int exit_code = 0;
  const auto options = mpt::shell::parse_args(argc, argv, message, exit_code);
  if (!options) {
    std::fputs(message.c_str(), exit_code == 0 ? stdout : stderr);
    return exit_code;
  }
#if defined(MPT_SHELL_FAKE_UNLOCK)
  // mpt_shell_fake_unlock: the party title with a test_unlock_all_runtime factory, and the
  // scripted launcher for windowed runs.
  const mpt::shell::ShellTitles titles{mpt::test::fake_unlock_party_shell_title()};
  return mpt::shell::run(*options, titles, [](const mpt::shell::UiHost& host) -> std::unique_ptr<mpt::shell::IOverlay> {
    return std::make_unique<ScriptedLauncher>(host);
  });
#elif defined(MPT_SHELL_FAKE_PARTY)
  // mpt_shell_fake_party (M4-06): the title plays the whole-party script by itself.
  const mpt::shell::ShellTitles titles{mpt::test::fake_party_shell_title()};
  return mpt::shell::run(*options, titles);
#else
  mpt::shell::ShellTitle title = mpt::test::fake_shell_title();
  if (driver.audio) {
    title.runtime = [] { return std::make_unique<AudibleRuntime>(); };
    title.adapter = [](mpt::ITitleRuntime& runtime) -> std::unique_ptr<mpt::ITitleAdapter> {
      const auto* audible = dynamic_cast<const AudibleRuntime*>(&runtime);
      if (!audible) return nullptr;
      return std::make_unique<mpt::test::FakeAdapter>(audible->inner());
    };
  }
  const mpt::shell::ShellTitles titles{title};
  if (!driver.stall_at && !driver.pause_at) return mpt::shell::run(*options, titles);
  // The shell creates the overlay only for a windowed run without --replay.
  if (options->headless || options->replay) std::fprintf(stderr, "test driver: stall and pause need a windowed --title run\n");
  return mpt::shell::run(*options, titles, [driver](const mpt::shell::UiHost& host) -> std::unique_ptr<mpt::shell::IOverlay> {
    return std::make_unique<TestDriver>(host, driver);
  });
#endif
}
