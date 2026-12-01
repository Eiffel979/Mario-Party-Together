// mpt_shell_fake: the real shell (mpt_shell_app) with FakeRuntime registered as mp4
// instead of the generated registration. Headless smoke tests drive it (P1-06).

#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "app.h"
#include "fake_title.h"

#ifdef MPT_SHELL_FAKE_UNLOCK
#include "mpt/core/party.h"
#include "overlay.h"
#include "ui_host.h"

namespace {

// mpt_shell_fake_unlock's stand-in for the launcher (ADR 0008, "Test-only unlock-all
// sessions"): it starts the fake party through IShellCommands::requestStart, as the real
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
  const mpt::shell::ShellTitles titles{mpt::test::fake_shell_title()};
  return mpt::shell::run(*options, titles);
#endif
}
