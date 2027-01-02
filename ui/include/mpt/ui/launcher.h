#pragma once

// The player-facing launcher (P1-23, ADR 0010): library and import flow, local seating
// and the pause overlay, built on RmlUi and drawn through the shell's presenter.

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "mpt/ui/model/import_flow.h"
#include "mpt/ui/model/net_overlay.h"
#include "mpt/ui/model/online_room.h"
#include "overlay.h"
#include "ui_host.h"

namespace mpt::ui {

// The online session, as the code that ticks its driver offers it (P2-62). Both functions are
// called on the main thread, between ticks.
struct OnlineSession {
  // read_status() (net_status.h) of the driver, once per update. Empty: no online session. Keep
  // answering after the end, until the shell session has stopped.
  std::function<std::optional<NetStatus>()> status{};
  // The player confirmed: PeerDriver::leave() or HostDriver::endSession().
  // The driver must be ticked on until its connections are closed, also after the shell session
  // has stopped, or the other players learn of it only seconds later as a lost connection.
  std::function<void(NetCommand)> command{};
};

struct LauncherOptions {
  // The folder holding screens/ and assets/. Empty: ui/ next to the executable, or
  // else the source tree this build came from (developer builds, Phase 1).
  std::filesystem::path asset_root{};
  // Opens the rulesets folder in the system's file manager. Empty: SDL_OpenURL. Tests
  // replace it, so that no window opens.
  std::function<bool(const std::string&)> open_folder{};
  OnlineSession online{};
  // The room owner (P2-60), which outlives the launcher and is ticked before every update of it.
  // Null: no online rooms, and the library does not offer them.
  IOnlineRoom* room = nullptr;
  // Checks and builds dumps. Null: asset-import. For tests, as open_folder.
  ImportBackend* import_backend = nullptr;
  // Prepares encryption, once at startup; false: online play is not available on this PC, and
  // the library says so. Empty: net::crypto::initialize().
  std::function<bool()> start_encryption{};
};

// Null if RmlUi or the documents could not be loaded (the reason is printed). Call on
// the main thread, after the window and renderer exist. One launcher at a time.
std::unique_ptr<shell::IOverlay> make_launcher(const shell::UiHost& host, const LauncherOptions& options = {});

}  // namespace mpt::ui
