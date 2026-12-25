#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include <cstdio>
#include <optional>
#include <string>

#include "app.h"
#include "mpt/ui/launcher.h"
#include "mpt/ui/model/net_status.h"
#include "online_game.h"
#include "titles.h"

namespace {

// The launcher's view of the shell's online game (P2-62, #183).
mpt::ui::LauncherOptions launcher_options(const mpt::shell::UiHost& host) {
  mpt::ui::LauncherOptions options;
  options.online.status = [game = host.online_game]() -> std::optional<mpt::ui::NetStatus> {
    const mpt::shell::OnlineGame* g = game ? game() : nullptr;
    if (g == nullptr) return std::nullopt;
    mpt::ui::NetSetup setup;  // recovery and rejoin stay off until #168 and the #189 amendment are done
    setup.frame_period_us = g->frame_period_us();
    if (g->host()) return mpt::ui::read_status(*g->host(), g->endpoint(), g->seats(), g->peers(), setup, g->now_us());
    return mpt::ui::read_status(*g->peer(), g->endpoint(), g->peers().at(mpt::net::lockstep::kHostPeer), g->seats(),
                                setup, g->now_us());
  };
  options.online.command = [game = host.online_game](mpt::ui::NetCommand) {
    // Both commands that reach this (leave, end for everyone) are stop(): it knows this PC's role.
    if (mpt::shell::OnlineGame* g = game ? game() : nullptr) g->stop();
  };
  return options;
}

}  // namespace

int main(int argc, char** argv) {
  SDL_SetMainReady();

  std::string message;
  int exit_code = 0;
  const auto options = mpt::shell::parse_args(argc, argv, message, exit_code);
  if (!options) {
    std::fputs(message.c_str(), exit_code == 0 ? stdout : stderr);
    return exit_code;
  }
  mpt::shell::ShellTitles titles;
  mpt::shell::register_titles(titles);  // generated from the enabled runtime targets
  // Every session and runtime is gone once run() returns or unwinds; then release what titles
  // keep for the process (ADR 0008, "Game module kept loaded for the process"), last
  // registered first. The guard also runs it while an exception from run() unwinds. The
  // catch-and-rethrow is what makes that unwinding happen: for an exception that no handler
  // catches, whether the stack unwinds before std::terminate is implementation-defined.
  struct ShutdownGuard {
    const mpt::shell::ShellTitles& titles;
    ~ShutdownGuard() { mpt::shell::shutdown_titles(titles); }
  };
  try {
    const ShutdownGuard shutdown_guard{titles};
    // The launcher (ui/, ADR 0010). run() creates it only for a windowed live run.
    return mpt::shell::run(*options, titles,
                           [](const mpt::shell::UiHost& host) {
                             return mpt::ui::make_launcher(host, launcher_options(host));
                           });
  } catch (...) {
    throw;  // shutdown_titles has run; the exception still ends the process as before
  }
}
