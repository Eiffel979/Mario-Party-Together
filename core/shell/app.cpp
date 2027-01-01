#include "app.h"

#include <SDL3/SDL.h>

#include <charconv>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "audio_out.h"
#include "event_routing.h"
#include "frame_loop.h"
#include "frame_stats.h"
#include "mpt/asset_import/build.h"
#include "mpt/asset_import/importer.h"
#include "mpt/asset_import/process.h"
#include "mpt/core/input.h"
#include "mpt/core/replay.h"
#include "mpt/core/session.h"
#include "mpt/core/title_registry.h"
#include "mpt/input/sdl_input.h"
#include "online_boot.h"
#include "online_game.h"
#include "overlay.h"
#include "pacer.h"
#include "presenter.h"
#include "save_store.h"
#include "session_record.h"
#include "ui_host.h"
#include "user_dirs.h"

namespace mpt::shell {
namespace {

constexpr std::string_view kUsage =
    "Usage: mario-party-together [options]\n"
    "  --title ID             Start a session of a title (mp1-mp10)\n"
    "  --dump PATH            The game dump to build and run for --title\n"
    "  --seed N               Session seed (default: chosen by the shell and recorded)\n"
    "  --scale N              Internal render scale (presentation only)\n"
    "  --widescreen           16:9 output (presentation only)\n"
    "  --record FILE          Record the session to FILE (.mptr) instead of\n"
    "                         <user dir>/replays/<title>-<seed>-<n>.mptr\n"
    "  --embed-save           With --record: put the initial save image in the replay\n"
    "  --replay FILE          Play a replay in the window and check its hash trail\n"
    "  --verify-replay FILE   Check a replay headless and print its hash trail\n"
    "  --test-unlock-all      Testing only: boot with every minigame and board unlocked\n"
    "                         (titles that support it). It changes the game, so these\n"
    "                         sessions are not recorded; not with --record, --replay\n"
    "                         or --verify-replay. Saves are not kept: the save slot\n"
    "                         stays as it was\n"
    "  --user-dir PATH        User data folder (default: the platform's preference folder)\n"
    "  --stats                Print frame timing at exit\n"
    "  --headless             Run without a visible window or audio device\n"
    "  --frames N             Exit after N frames\n"
    "  --identify PATH        Identify a game dump against the known-dump list and exit\n"
    "  --version              Print the version and exit\n"
    "  --help                 Print this help and exit\n";

// Behind by more than this, the pacer drops the backlog instead of fast-forwarding.
constexpr std::uint64_t kMaxLagNs = 250'000'000;
// Idle wait when no frame is due (no session, paused, UI focus).
constexpr std::uint64_t kIdleFrameNs = 1'000'000'000ull / 60;
// Closing the application gives an online game this long to say goodbye to the other players.
constexpr std::uint64_t kQuitDrainNs = 2'000'000'000;
// --stats keeps one uint32_t per stepped frame; this covers a 20-turn party (about 1 MB)
// without reallocating, and the vector still grows past it.
constexpr std::size_t kStatsReserveFrames = std::size_t{1} << 18;

std::optional<std::vector<std::byte>> read_file(const std::filesystem::path& path, std::string& error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "cannot read " + display_path(path);
    return std::nullopt;
  }
  const std::vector<char> chars((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::vector<std::byte> out(chars.size());
  for (std::size_t i = 0; i < chars.size(); ++i) out[i] = static_cast<std::byte>(chars[i]);
  return out;
}

std::string hex64(std::uint64_t v) {
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
  return buf;
}

// Same layout as the committed .trail.txt sidecars (ADR 0006): "<frame> <state_hash>".
void print_trail(const std::vector<ReplayCheckpoint>& trail) {
  for (const ReplayCheckpoint& c : trail) {
    std::printf("%llu %s\n", static_cast<unsigned long long>(c.frame), hex64(c.state_hash).c_str());
  }
}

bool path_exists(const std::filesystem::path& path) {
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

// The image a replay that does not embed its initial save needs (ADR 0006 amendment for
// M4-06, point 2): from the local media store when it holds that digest, otherwise the
// user's own save slot, matched by digest in session_config_for. Never written back
// (ephemeral, ADR 0004 rule 6).
std::optional<SaveMedia> supplied_save_media(const ReplayHeader& header, const UserDirs& dirs, TitleId title,
                                             std::string_view region) {
  std::string error;
  if (!header.blank_save_media() && !header.embedded_save_media) {
    const std::filesystem::path stored = replay_media_path(replays_dir(dirs.root), header.save_media_sha256);
    if (path_exists(stored)) {
      std::optional<SaveMedia> media = load_save_media(stored, error);
      if (media && save_media_digest(media) == header.save_media_sha256) return media;
      std::fprintf(stderr, "replay: ignoring a damaged copy in the media store\n");
    }
  }
  return load_save_media(save_slot_path(dirs.saves, title, region), error);
}

// The build fingerprint a summary names: the build manifest's runtime_build_version
// (asset-import build.h), or "none" for a test registration without a build.
void read_runtime_build(const VerifiedDump& dump, SessionSummary& summary) {
  summary.runtime_build = "none";
  summary.runtime_unpinned = false;
  if (dump.build_dir.empty()) return;
  std::ifstream in(dump.build_dir / "manifest.json", std::ios::binary);
  if (!in) return;
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::string error;
  if (const std::optional<asset_import::BuildManifest> manifest = asset_import::BuildManifest::parse(text, error)) {
    if (!manifest->runtime_build_version.empty()) summary.runtime_build = manifest->runtime_build_version;
    summary.runtime_unpinned = manifest->unpinned;
  }
}

const ShellTitle* find_title(const ShellTitles& titles, TitleId id) {
  for (const ShellTitle& t : titles) {
    if (t.id == id) return &t;
  }
  return nullptr;
}

// With `test_unlock_all`, a title's test-only unlock-all runtime replaces its normal one.
TitleRegistry make_registry(const ShellTitles& titles, bool test_unlock_all = false) {
  TitleRegistry registry;
  for (const ShellTitle& t : titles) {
    const bool unlocked = test_unlock_all && t.test_unlock_all_runtime;
    if (test_unlock_all && !unlocked) {
      std::fprintf(stderr, "--test-unlock-all: %s has no unlock-all mode; it boots normally\n",
                   std::string(to_string(t.id)).c_str());
    }
    if (Result added = registry.add(t.id, unlocked ? t.test_unlock_all_runtime : t.runtime, t.adapter); !added) {
      std::fprintf(stderr, "title registration: %s\n", added.error().c_str());
    }
  }
  return registry;
}

// known_dumps.json is copied next to the executable at build time.
std::filesystem::path known_dumps_path() {
  const char* base = SDL_GetBasePath();
  return std::filesystem::path(base ? base : "") / "data" / "known_dumps.json";
}

std::optional<asset_import::KnownDumps> load_known_dumps(std::string& error) {
  return asset_import::KnownDumps::load(known_dumps_path(), error);
}

int identify(const std::filesystem::path& path) {
  std::string error;
  auto known = load_known_dumps(error);
  if (!known) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  const asset_import::Importer importer(std::move(*known));
  const asset_import::IdentifyReport report = importer.identify(path);
  std::printf("format:  %s\n", std::string(asset_import::to_string(report.format)).c_str());
  if (!report.sha256.empty()) std::printf("sha256:  %s\n", report.sha256.c_str());
  if (report.match) {
    std::printf("match:   %s %s rev %s\n", std::string(to_string(report.match->title)).c_str(),
                report.match->region.c_str(), report.match->revision.c_str());
    return 0;
  }
  std::fprintf(stderr, "%s\n", report.message.c_str());
  return 1;
}

// The VerifiedDump for a title: built from --dump through asset-import (the only way to
// make one for a real title, ADR 0009), or a test registration's synthetic dump.
std::variant<VerifiedDump, Result> resolve_dump(const ShellTitle& title, const AppOptions& options,
                                                const UserDirs& dirs) {
  const std::string name(to_string(title.id));
  if (!options.dump) {
    if (title.synthetic_dump) return *title.synthetic_dump;
    return Result::failure("--dump is required to run " + name);
  }
  std::string error;
  auto known = load_known_dumps(error);
  if (!known) return Result::failure(error);
  const asset_import::Importer importer(std::move(*known));
  const asset_import::IdentifyReport report = importer.identify(*options.dump);
  if (!report.match) return Result::failure(report.message.empty() ? "unknown dump" : report.message);
  if (report.match->title != title.id) {
    return Result::failure("that dump is " + std::string(to_string(report.match->title)) + ", not " + name);
  }
  if (!title.recipe) return Result::failure("this build has no local build recipe for " + name);

  const std::unique_ptr<asset_import::BuildRecipe> recipe = title.recipe();
  std::optional<asset_import::DumpForBuild> dump = asset_import::dump_for_build(report, *options.dump, error);
  if (!dump) return Result::failure(error);
  asset_import::SystemProcessRunner runner;
  asset_import::BuildCache cache(dirs.cache, runner);
  asset_import::BuildRequest request;
  request.dump = std::move(*dump);
  request.progress = [](const asset_import::BuildProgress& p) {
    std::printf("build: [%zu/%zu] %s\n", p.stage_index + 1, p.stage_count, p.stage.c_str());
  };
  std::optional<asset_import::BuildOutcome> outcome = cache.build(*recipe, request, error);
  if (!outcome) return Result::failure("build failed: " + error);
  std::optional<VerifiedDump> verified = asset_import::make_verified(report, *outcome, error);
  if (!verified) return Result::failure(error);
  return *verified;
}

// Host randomness is fine here: the seed is chosen once, outside game logic, and recorded
// in the replay header (ADR 0010 §3.4, ADR 0006).
std::uint64_t pick_seed() {
  std::random_device device;
  const std::uint64_t hi = device();
  const std::uint64_t lo = device();
  return (hi << 32) ^ lo ^ SDL_GetTicksNS();
}

template <typename T>
std::optional<T> take_or_print(std::variant<T, Result> v, const char* context, std::string* error = nullptr) {
  if (Result* failure = std::get_if<Result>(&v)) {
    std::fprintf(stderr, "%s: %s\n", context, failure->error().c_str());
    if (error) *error = failure->error();
    return std::nullopt;
  }
  return std::get<T>(std::move(v));
}

// --verify-replay: no window, no audio, no UI (ADR 0010 §3.5). Prints the trail and
// exits non-zero on the first mismatch.
int run_verify_replay(const AppOptions& options, const ShellTitles& titles) {
  std::string error;
  const std::optional<UserDirs> dirs = user_dirs(options.user_dir, error);
  if (!dirs) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  const std::optional<std::vector<std::byte>> bytes = read_file(*options.verify_replay, error);
  if (!bytes) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  std::optional<Replay> replay = take_or_print(decode_replay(*bytes), "replay");
  if (!replay) return 1;
  const ShellTitle* title = find_title(titles, replay->header.title);
  if (!title) {
    std::fprintf(stderr, "replay: %s is not available in this build\n",
                 std::string(to_string(replay->header.title)).c_str());
    return 1;
  }
  std::optional<VerifiedDump> dump = take_or_print(resolve_dump(*title, options, *dirs), "dump");
  if (!dump) return 1;
  const std::optional<SaveMedia> slot = supplied_save_media(replay->header, *dirs, title->id, dump->region);
  std::optional<SessionConfig> config = take_or_print(session_config_for(replay->header, *dump, slot), "replay");
  if (!config) return 1;
  config->runtime.internal_scale = options.internal_scale;
  config->runtime.widescreen = options.widescreen;

  const TitleRegistry registry = make_registry(titles);
  std::optional<std::unique_ptr<Session>> session = take_or_print(Session::start(registry, *config), "session");
  if (!session) return 1;
  const ReplayVerification v = verify_replay(**session, *replay);
  print_trail(v.trail);
  std::printf("%s\n", party_line((*session)->director()).c_str());
  if (!v.status) {
    std::fprintf(stderr, "%s\n", v.status.error().c_str());
    return 1;
  }
  std::printf("replay OK: %llu frames, %zu checkpoints\n", static_cast<unsigned long long>(v.frames_played),
              replay->checkpoints.size());
  return 0;
}


class Shell final : public IShellCommands {
 public:
  Shell(const AppOptions& options, const ShellTitles& titles, UserDirs dirs, SDL_Renderer* renderer)
      : options_(options), titles_(titles), dirs_(std::move(dirs)),
        registry_(make_registry(titles, options.test_unlock_all)), presenter_(renderer) {}

  // IShellCommands: queued, applied at the top of the next loop iteration.
  void requestStart(const StartRequest& request) override { pending_start_ = request; }
  void requestPause() override { pending_pause_ = true; }
  void requestResume() override { pending_resume_ = true; }
  void requestStop() override { pending_stop_ = true; }
  void requestQuit() override { running_ = false; }

  void set_overlay(IOverlay* overlay) { overlay_ = overlay; }

  // What the launcher may see and use (ui_host.h). The pointers stay valid for the
  // Shell's lifetime.
  UiHost ui_host(SDL_Window* window) {
    UiHost host;
    host.commands = this;
    host.window = window;
    host.ports = &input_.ports();
    for (const ShellTitle& t : titles_) host.titles.push_back(t.id);
    host.recipe = [this](TitleId id) -> std::unique_ptr<asset_import::BuildRecipe> {
      const ShellTitle* title = find_title(titles_, id);
      return title && title->recipe ? title->recipe() : nullptr;
    };
    host.user_dir = dirs_.root;
    host.cache_dir = dirs_.cache;
    host.known_dumps = known_dumps_path();
    host.status = [this] {
      SessionStatus s;
      s.running = session_ != nullptr;
      s.paused = loop_ && loop_->paused();
      s.online_boot = pending_boot_ ? OnlineBootState::booting
                      : booted_     ? OnlineBootState::waiting
                                    : OnlineBootState::none;
      s.start_failures = start_failures_;
      s.last_error = last_error_;
      const PartySnapshot& party = session_ ? session_->director().party() : last_party_;
      s.phase = party.phase;
      s.turn = party.turn;
      s.max_turns = party.max_turns;
      s.replay_path = replay_path_;
      return s;
    };
    host.boot_online = [this](std::unique_ptr<OnlineBoot> boot) { pending_boot_ = std::move(boot); };
    host.drop_online_boot = [this] {
      pending_boot_.reset();
      booted_.reset();
    };
    host.start_online = [this](net::lobby::StartId start_id, std::unique_ptr<OnlineParts> parts) {
      drop_pending_online();
      pending_online_ = std::move(parts);
      pending_online_id_ = start_id;
    };
    host.online_game = [this] { return online_.get(); };
    return host;
  }

  // Starts the session the command line asks for. False on failure (already printed).
  bool start_from_options() {
    if (options_.replay) return start_replay(*options_.replay);
    if (!options_.title) return true;  // no session: an empty window until the UI asks
    const ShellTitle* title = find_title(titles_, *options_.title);
    if (!title) {
      std::fprintf(stderr, "%s is not available in this build\n", std::string(to_string(*options_.title)).c_str());
      return false;
    }
    std::optional<VerifiedDump> dump = take_or_print(resolve_dump(*title, options_, dirs_), "dump");
    if (!dump) return false;
    record_override_ = options_.record;  // this session only; launcher sessions record automatically
    return start_live(*dump, options_.seed);
  }

  int loop() {
    std::uint64_t presented = 0;
    if (options_.stats) frame_stats_.reserve(kStatsReserveFrames);
    while (running_) {
      // E7 frame time (P1-24 a): from here to the end of present(), not the pacing sleep.
      const std::uint64_t iteration_start = SDL_GetTicksNS();
      apply_requests();
      poll_events();
      if (!running_) break;
      if (options_.max_frames && presented >= *options_.max_frames) break;

      bool stepped = false;
      FrameRate step_rate{};
      const std::uint64_t t0 = SDL_GetTicksNS();
      if (loop_) {
        const bool ui_focus = overlay_ && overlay_->hasFocus();
        // Game input becoming live again (resume, a screen losing focus) masks what is
        // held, so the press that resumed never reaches the game (ADR 0010 §3.3), and
        // starts a new pacing segment, so the frames not stepped are not caught up in a
        // burst. This runs before tick(), so before the next sample().
        if (input_gate_.update(!loop_->paused() && !ui_focus, input_)) pacer_.reset(SDL_GetTicksNS());
        const FrameLoop::Tick tick = loop_->tick(ui_focus);
        if (tick == FrameLoop::Tick::stepped) {
          stepped = true;
          step_rate = session_->runtime().frameRate();  // the rate read after this step (ADR 0003 rule 2)
          presenter_.upload(session_->runtime().video());
          if (!options_.headless) audio_.push(session_->runtime().audio());
        } else if (tick == FrameLoop::Tick::failed) {
          std::fprintf(stderr, "session: %s\n", loop_->failure()->error().c_str());
          exit_code_ = 1;
          running_ = false;
        } else if (tick == FrameLoop::Tick::input_ended) {
          running_ = false;  // a replay has played to its end
        }
      } else if (online_) {
        stepped = tick_online();
        if (stepped) step_rate = session_->runtime().frameRate();
      }
      tick_closing();
      // Underrun counting (P1-24 b): an iteration that does not step puts nothing, so a
      // drain is expected; so is one that ends the session (input_ended, failed, or a
      // replay mismatch that cleared running_). An online game that waits for a frame is
      // still playing: if the queue runs dry then, that is a real underrun.
      const bool waiting = online_ && online_->playing();
      if ((!stepped && !waiting) || !running_) audio_.disarm();
      if (stepped) note_step_time(SDL_GetTicksNS() - t0);

      if (overlay_) overlay_->update(SDL_GetTicksNS());
      if (!running_) audio_.disarm();  // the overlay asked to quit
      presenter_.present(options_.widescreen, overlay_);
      if (stepped && options_.stats) frame_stats_.add(SDL_GetTicksNS() - iteration_start, step_rate);
      ++presented;
      pace(stepped);
    }
    audio_.disarm();  // before end_session()'s verify and print work
    end_session();
    drain_closing();
    if (replay_failed_) exit_code_ = 1;
    std::printf("Shell exited after %llu frame(s)\n", static_cast<unsigned long long>(presented));
    if (options_.stats) print_stats();
    return exit_code_;
  }

 private:
  bool start_live(const VerifiedDump& dump, std::optional<std::uint64_t> seed) {
    last_error_.clear();
    reset_recording();
    const std::optional<std::filesystem::path> record_path = std::exchange(record_override_, std::nullopt);
    const ShellTitle* title = find_title(titles_, dump.title);
    if (!title) {
      last_error_ = std::string(to_string(dump.title)) + " is not available in this build";
      return false;
    }
    slot_ = save_slot_path(dirs_.saves, dump.title, dump.region);
    // An unreadable slot is moved aside, never overwritten (save_store.h).
    SlotOpen opened = open_save_slot(*slot_);
    if (!opened.warning.empty()) std::fprintf(stderr, "save: %s\n", opened.warning.c_str());
    std::optional<SaveMedia> initial = std::move(opened.initial);
    SessionConfig config;
    config.dump = dump;
    config.runtime.seed = seed ? *seed : pick_seed();
    config.runtime.internal_scale = options_.internal_scale;
    config.runtime.widescreen = options_.widescreen;
    config.runtime.save_media = std::move(initial);

    FrameLoopHooks hooks;
    hooks.sample = [this](std::uint64_t frame) -> std::optional<InputFrame> { return input_.sample(frame); };
    // A --test-unlock-all session is ephemeral (ADR 0004 rule 6): a test-only switch never
    // changes the user's real save progress.
    if (opened.persist && !options_.test_unlock_all) {
      hooks.persist = [this](const SaveMedia& media) {
        if (Result stored = store_save_media(*slot_, media); !stored) {
          std::fprintf(stderr, "save: %s\n", stored.error().c_str());
        }
      };
    }

    // Every live session records (ADR 0006 amendment for M4-06), except under
    // --test-unlock-all: a replay cannot record the unlock, so it would never verify
    // (ADR 0008 amendment "Test-only unlock-all sessions").
    if (options_.test_unlock_all) {
      if (!start_session(config, std::move(hooks), nullptr)) return false;
      std::printf("--test-unlock-all: testing only, this session is not recorded and its saves are not kept\n");
      return true;
    }
    // Nothing is written until the session stops, so a start that fails leaves no file.
    const bool embed = record_path && options_.embed_save;
    {
      std::optional<ReplayHeader> header = take_or_print(make_replay_header(config, embed), "record", &last_error_);
      if (!header) return false;
      recorder_.emplace(std::move(*header));
    }
    auto_named_ = !record_path;
    replay_path_ =
        record_path ? *record_path : next_replay_path(replays_dir(dirs_.root), dump.title, config.runtime.seed);
    if (!embed && config.runtime.save_media) initial_media_ = config.runtime.save_media;
    summary_ = SessionSummary{};
    summary_.shell_version = MPT_VERSION;
    read_runtime_build(dump, summary_);
    summary_.title = dump.title;
    summary_.seed = config.runtime.seed;
    summary_.dump_sha256 = dump.sha256;
    if (!start_session(config, std::move(hooks), &*recorder_)) {
      reset_recording();
      return false;
    }
    std::printf("recording to %s\n", display_path(replay_path_).c_str());
    return true;
  }

  // Forgets the last session's recording and party, before any new session.
  void reset_recording() {
    recorder_.reset();
    replay_path_.clear();
    initial_media_.reset();
    auto_named_ = false;
    last_party_ = PartySnapshot{};
  }

  bool start_replay(const std::filesystem::path& path) {
    reset_recording();  // playback never records
    std::string error;
    std::optional<std::vector<std::byte>> bytes = read_file(path, error);
    if (!bytes) {
      std::fprintf(stderr, "%s\n", error.c_str());
      return false;
    }
    playback_ = take_or_print(decode_replay(*bytes), "replay");
    if (!playback_) return false;
    const ShellTitle* title = find_title(titles_, playback_->header.title);
    if (!title) {
      std::fprintf(stderr, "replay: %s is not available in this build\n",
                   std::string(to_string(playback_->header.title)).c_str());
      return false;
    }
    std::optional<VerifiedDump> dump = take_or_print(resolve_dump(*title, options_, dirs_), "dump");
    if (!dump) return false;
    const std::optional<SaveMedia> slot = supplied_save_media(playback_->header, dirs_, title->id, dump->region);
    std::optional<SessionConfig> config = take_or_print(session_config_for(playback_->header, *dump, slot), "replay");
    if (!config) return false;
    config->runtime.internal_scale = options_.internal_scale;
    config->runtime.widescreen = options_.widescreen;

    reader_.emplace(*playback_);
    next_checkpoint_ = 0;
    FrameLoopHooks hooks;
    hooks.sample = [this](std::uint64_t) -> std::optional<InputFrame> {
      InputFrame in;
      if (!reader_->next(in)) return std::nullopt;
      return in;
    };
    // No persist hook: a replay session is ephemeral (ADR 0004 rule 6).
    hooks.after_step = [this](Session& session) { check_replay_checkpoint(session); };
    return start_session(*config, std::move(hooks), nullptr);
  }

  bool start_session(const SessionConfig& config, FrameLoopHooks hooks, ReplayRecorder* recorder) {
    if (!open_session(config)) return false;
    hooks.minigame_changed = [this](const std::optional<MinigameId>& id) { follow_minigame(id); };
    loop_ = std::make_unique<FrameLoop>(*session_, std::move(hooks), recorder);
    begin_play(config.dump.title, config.runtime.seed);
    return true;
  }

  // The boot of an online game (#183), before the lobby's Go. Its save media is the host's, so nothing
  // is loaded from or written to this PC's slot. It is not recorded yet: P2-38 adds the host's replay.
  void boot_online(OnlineBoot boot) {
    last_error_.clear();
    reset_recording();
    OnlineBootResult result;
    result.start_id = boot.start_id;
    if (options_.test_unlock_all) {
      last_error_ = "--test-unlock-all changes the game, so it cannot be played online";  // titles.h
    } else {
      boot.config.runtime.internal_scale = options_.internal_scale;
      boot.config.runtime.widescreen = options_.widescreen;
      OnlineBootRun run = run_online_boot(registry_, boot.config, std::move(boot.tick_room),
                                          [] { return SDL_GetTicksNS() / 1000; });
      result.room_error = std::move(run.room_error);
      std::optional<std::unique_ptr<Session>> started = take_or_print(std::move(run.session), "session", &last_error_);
      if (started) {
        booted_ = BootedSession{boot.start_id, boot.config.dump.title, boot.config.runtime.seed, std::move(*started)};
        result.booted = true;
      }
    }
    if (!result.booted) {
      ++start_failures_;
      if (last_error_.empty()) last_error_ = "the online game could not start";
      result.error = last_error_;
    }
    // The helper is gone. First what the player did meanwhile, then the room (item 3 of the amendment).
    poll_events();
    result.quit = !running_;
    // Each of these takes the Session away, now or at the top of the next iteration. To say `booted`
    // would let the others start a game that this PC no longer has.
    if (result.booted && (!booted_ || pending_stop_ || pending_start_ || pending_boot_)) {
      booted_.reset();
      result.booted = false;
      result.given_up = true;
    }
    if (boot.done) boot.done(result);
  }

  // The lobby's Go: the booted Session starts to play.
  bool start_online(net::lobby::StartId start_id, OnlineParts parts) {
    last_error_.clear();
    // First of all: a Go that comes too late must end neither an offline game nor another attempt.
    if (!booted_ || booted_->start_id != start_id) {
      last_error_ = "the game was not loaded for this start";
      OnlineGame::abandon(parts, SDL_GetTicksNS() / 1000);
      return false;
    }
    std::optional<BootedSession> booted = std::exchange(booted_, std::nullopt);
    end_session();
    adopt_session(std::move(booted->session), booted->title);
    online_minigame_.reset();
    online_ = OnlineGame::create(
        std::move(parts), *session_, [this](std::uint64_t t) { return input_.sample(t).pads; },
        [this](Session& session) {
          if (!options_.headless) audio_.push(session.runtime().audio(), true);
          const std::optional<MinigameId>& current = session.director().party().current_minigame;
          if (current != online_minigame_) follow_minigame(online_minigame_ = current);
        });
    if (!online_) {
      OnlineGame::abandon(parts, SDL_GetTicksNS() / 1000);
      last_error_ = "the online game could not start";
      end_session();
      return false;
    }
    begin_play(booted->title, booted->seed);
    return true;
  }

  // One network tick, whatever the UI does (online_game.h). True if it stepped a frame.
  bool tick_online() {
    const bool ui_focus = overlay_ && overlay_->hasFocus();
    // Masks what is held when a menu closes, as offline. The pacer runs on: the game never stopped.
    (void)input_gate_.update(!ui_focus && !online_->ended(), input_);
    const bool had_ended = online_->ended();
    const std::size_t steps = online_->tick(SDL_GetTicksNS() / 1000, ui_focus);
    if (steps != 0) presenter_.upload(session_->runtime().video());
    if (!had_ended && online_->ended() && !online_->step_error().empty()) {
      std::fprintf(stderr, "session: %s\n", online_->step_error().c_str());
    }
    return steps != 0;
  }

  // Online games whose session has stopped, until their connections are closed.
  void tick_closing() {
    for (const auto& game : closing_) game->tick(SDL_GetTicksNS() / 1000, false);
    std::erase_if(closing_, [](const std::unique_ptr<OnlineGame>& game) { return game->closed(); });
  }

  // An online start that never happens still has other PCs waiting for it.
  void drop_pending_online() {
    if (pending_online_) OnlineGame::abandon(*pending_online_, SDL_GetTicksNS() / 1000);
    pending_online_.reset();
  }

  void drain_closing() {
    drop_pending_online();
    const std::uint64_t until = SDL_GetTicksNS() + kQuitDrainNs;
    while (!closing_.empty() && SDL_GetTicksNS() < until) {
      tick_closing();
      SDL_DelayNS(kIdleFrameNs);
    }
    for (const auto& game : closing_) game->close_now(SDL_GetTicksNS() / 1000);
    closing_.clear();
  }

  // The first half of every session start: the Session and the title's input profile.
  bool open_session(const SessionConfig& config) {
    std::optional<std::unique_ptr<Session>> started =
        take_or_print(Session::start(registry_, config), "session", &last_error_);
    if (!started) return false;
    adopt_session(std::move(*started), config.dump.title);
    return true;
  }

  void adopt_session(std::unique_ptr<Session> session, TitleId title) {
    session_ = std::move(session);
    // The title's installed input profile (input/ title_profile.h), before the first
    // sample(). A missing or invalid file falls back to the built-in default with a
    // warning and never fails the start. Replays carry mapped InputFrames, so this does
    // not affect determinism.
    const input::TitleProfileLoad profile = input_.load_title_profile(title);
    std::printf("input: %s profile\n", profile.from_file() ? display_path(profile.source).c_str() : "built-in default");
  }

  void follow_minigame(const std::optional<MinigameId>& id) {
    const std::string minigame = id ? id->str() : std::string();
    input_.mapper().set_minigame(minigame);
    const input::Profile* active = input_.mapper().profile(0);
    if (!minigame.empty() && active && active->minigames.contains(minigame)) {
      std::printf("input: %s override\n", minigame.c_str());
    }
  }

  // The second half: input and pacing start now.
  void begin_play(TitleId title, std::uint64_t seed) {
    audio_.resume();  // the last session's end paused the device
    // A pad plugged in mid-party must not add a player (input/ ports.h).
    input_.ports().set_auto_assign(false);
    // Whatever is held as the session starts (the launcher's confirm press) is not a press
    // in the game. Explicit here because a stop and a start can fall in one iteration,
    // which the gate below would not see as an edge.
    input_.mask_held_until_release();
    input_gate_ = GameInputGate{};
    pacer_.reset(SDL_GetTicksNS());
    std::printf("session: %s, seed %llu\n", std::string(to_string(title)).c_str(),
                static_cast<unsigned long long>(seed));
  }

  void end_session() {
    booted_.reset();  // one Session per title (ADR 0002 rule 10): it would block the next start
    if (!session_) return;
    audio_.disarm();  // a stop request: nothing more will be put
    const PartyDirector& director = session_->director();
    std::printf("%s\n", party_line(director).c_str());
    last_party_ = director.party();
    if (recorder_) write_recording(director);
    if (playback_ && !replay_failed_) {
      if (next_checkpoint_ != playback_->checkpoints.size()) {
        std::fprintf(stderr, "replay: stopped before checkpoint %zu of %zu\n", next_checkpoint_,
                     playback_->checkpoints.size());
        replay_failed_ = true;
      } else {
        std::printf("replay OK: %zu checkpoints\n", playback_->checkpoints.size());
      }
    }
    loop_.reset();
    if (online_) {
      online_->detach();  // leaves or ends the game if it still runs
      closing_.push_back(std::move(online_));
      tick_closing();  // the goodbye goes out now: the next session's boot can block for long
    }
    session_.reset();  // the adapter dies before the runtime (Session's destructor)
    input_.ports().set_auto_assign(true);
    input_.mapper().set_minigame("");
    input_.mapper().set_profile_all(input::builtin_default_profile());  // no title profile between sessions
    presenter_.clear_frame();
    audio_.pause();
  }

  // At session stop: the initial image (if any), the replay, then the summary (ADR 0006
  // amendment for M4-06, point 5), so a summary only ever names a replay that exists.
  void write_recording(const PartyDirector& director) {
    const Replay replay = recorder_->finish();
    recorder_.reset();
    if (auto_named_ && (path_exists(replay_path_) || path_exists(summary_path_for(replay_path_)))) {
      replay_path_ = next_replay_path(replays_dir(dirs_.root), summary_.title, summary_.seed);  // taken meanwhile
    }
    const auto fail = [this](const char* what, const Result& result) {
      std::fprintf(stderr, "record: %s: %s\n", what, result.error().c_str());
      exit_code_ = 1;
      replay_path_.clear();  // the UI never shows a replay that is not there
    };
    if (initial_media_) {
      const std::filesystem::path stored = replay_media_path(replays_dir(dirs_.root), save_media_digest(initial_media_));
      if (!path_exists(stored)) {
        if (Result written = store_save_media(stored, *initial_media_); !written) return fail("save image", written);
      }
    }
    if (Result written = write_file_atomic(replay_path_, encode_replay(replay)); !written) {
      return fail("replay", written);
    }
    std::printf("recorded %s\n", display_path(replay_path_).c_str());

    summary_.replay = summary_replay_path(replay_path_, dirs_.root);
    summary_.frames = replay.frame_count;
    summary_.failed = loop_ && loop_->failure().has_value();
    summary_.party = director.party();
    summary_.events = director.events().size();
    const std::string text = format_summary(summary_);
    const std::filesystem::path summary_path = summary_path_for(replay_path_);
    const auto* data = reinterpret_cast<const std::byte*>(text.data());
    if (Result written = write_file_atomic(summary_path, std::span<const std::byte>(data, text.size())); !written) {
      return fail("summary", written);
    }
    std::printf("summary %s\n", display_path(summary_path).c_str());
  }

  void check_replay_checkpoint(Session& session) {
    if (replay_failed_ || next_checkpoint_ >= playback_->checkpoints.size()) return;
    const ReplayCheckpoint& want = playback_->checkpoints[next_checkpoint_];
    if (session.frame() != want.frame) return;
    const ReplayCheckpoint got = checkpoint_of(session);
    if (!(got == want)) {
      std::fprintf(stderr, "replay: %s differs at frame %llu\n",
                   want.state_hash != got.state_hash ? "state hash" : "party digest",
                   static_cast<unsigned long long>(want.frame));
      replay_failed_ = true;
      running_ = false;
    }
    ++next_checkpoint_;
  }

  void apply_requests() {
    if (pending_stop_) {
      pending_stop_ = false;
      end_session();
    }
    if (pending_start_) {
      const StartRequest request = std::move(*pending_start_);
      pending_start_.reset();
      end_session();
      if (!start_live(request.dump, request.seed)) {
        // A start the launcher asked for that fails returns to the launcher with the
        // reason, and the shell keeps running (P1-23).
        ++start_failures_;
        if (last_error_.empty()) last_error_ = "the session could not start";
        if (!overlay_) exit_code_ = 1;
      }
    }
    if (pending_boot_) {
      const std::unique_ptr<OnlineBoot> boot = std::move(pending_boot_);
      end_session();
      boot_online(std::move(*boot));
    }
    if (pending_online_) {
      const std::unique_ptr<OnlineParts> parts = std::move(pending_online_);
      if (!start_online(pending_online_id_, std::move(*parts))) {
        ++start_failures_;
        if (last_error_.empty()) last_error_ = "the online game could not start";
      }
    }
    if (pending_pause_) {
      pending_pause_ = false;
      set_paused(true);
    }
    if (pending_resume_) {
      pending_resume_ = false;
      set_paused(false);
    }
  }

  void set_paused(bool paused) {
    if (!loop_ || loop_->paused() == paused) return;
    if (paused) {
      loop_->pause();
      audio_.pause();
    } else {
      loop_->resume();  // the input gate masks held inputs and resets pacing before the next step
      audio_.resume();
    }
  }

  void poll_events() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      switch (route_event(e, overlay_, input_)) {  // event_routing.h
        case EventOutcome::quit:
          running_ = false;
          break;
        case EventOutcome::toggle_pause:
          if (loop_) set_paused(!loop_->paused());
          break;
        case EventOutcome::none:
          break;
      }
    }
  }

  void pace(bool stepped) {
    if (options_.headless) return;
    const std::uint64_t now = SDL_GetTicksNS();
    // An online game ticks once per frame period, also when it waits for a frame.
    if (!stepped && !online_) {
      SDL_DelayNS(kIdleFrameNs);
      return;
    }
    // Pacing uses host time; game logic never sees it (ADR 0003 rule 3, CLAUDE.md rule 4).
    const std::uint64_t deadline = pacer_.advance(session_->runtime().frameRate());
    if (deadline > now) {
      SDL_DelayNS(deadline - now);
    } else if (now - deadline > kMaxLagNs) {
      pacer_.reset(now);
      ++late_resets_;
      // The backlog is dropped, so nothing will refill the drained audio queue: disarm,
      // and the next push tops it up to the pre-buffer again (#140, audio_queue.h).
      audio_.disarm();
    }
  }

  void note_step_time(std::uint64_t ns) {
    ++steps_;
    total_step_ns_ += ns;
    if (ns > max_step_ns_) max_step_ns_ = ns;
  }

  void print_stats() const {
    const double avg_us = steps_ ? static_cast<double>(total_step_ns_) / static_cast<double>(steps_) / 1000.0 : 0.0;
    std::printf("stats: %llu steps, avg %.1f us, max %.1f us, %llu pacing resets\n",
                static_cast<unsigned long long>(steps_), avg_us, static_cast<double>(max_step_ns_) / 1000.0,
                static_cast<unsigned long long>(late_resets_));
    // P1-24 c: E7's numbers on their own line, so the line above stays as it was.
    std::optional<std::uint64_t> underruns;
    std::optional<std::uint64_t> drops;
    std::optional<std::uint64_t> refills;
    if (!options_.headless && audio_.available()) {
      underruns = audio_.underrun_events();
      drops = audio_.drops();
      refills = audio_.refills();
    }
    std::printf("%s\n", format_stats_e7(frame_stats_, underruns, drops, refills).c_str());
  }

  const AppOptions& options_;
  const ShellTitles& titles_;
  UserDirs dirs_;
  TitleRegistry registry_;
  input::SdlInput input_;
  Presenter presenter_;
  AudioOut audio_;
  FramePacer pacer_;
  IOverlay* overlay_ = nullptr;
  GameInputGate input_gate_;
  std::uint64_t start_failures_ = 0;  // failed requestStart calls (ui_host.h SessionStatus)
  std::string last_error_;            // why the last start failed, for the launcher

  // Booted before the lobby's Go. Not session_: it is not stepped and samples no input yet.
  struct BootedSession {
    net::lobby::StartId start_id = 0;
    TitleId title{};
    std::uint64_t seed = 0;
    std::unique_ptr<Session> session;
  };
  std::optional<BootedSession> booted_;
  std::unique_ptr<Session> session_;
  std::unique_ptr<FrameLoop> loop_;       // offline sessions and replays
  std::unique_ptr<OnlineGame> online_;    // instead of loop_ in an online session
  std::vector<std::unique_ptr<OnlineGame>> closing_;
  std::optional<MinigameId> online_minigame_;
  std::optional<ReplayRecorder> recorder_;
  // Live-session recording (ADR 0006 amendment for M4-06). replay_path_ is where the
  // current session records, or where the last one was written; empty for playback.
  std::optional<std::filesystem::path> record_override_;  // --record, for the command-line session only
  std::filesystem::path replay_path_;
  bool auto_named_ = false;
  std::optional<SaveMedia> initial_media_;  // non-blank and not embedded: kept in the media store
  SessionSummary summary_;
  PartySnapshot last_party_;  // the Director's party when the last session ended
  std::optional<std::filesystem::path> slot_;
  std::optional<Replay> playback_;
  std::optional<ReplayReader> reader_;
  std::size_t next_checkpoint_ = 0;
  bool replay_failed_ = false;

  std::optional<StartRequest> pending_start_;
  std::unique_ptr<OnlineBoot> pending_boot_;
  std::unique_ptr<OnlineParts> pending_online_;
  net::lobby::StartId pending_online_id_ = 0;
  bool pending_pause_ = false;
  bool pending_resume_ = false;
  bool pending_stop_ = false;
  bool running_ = true;
  int exit_code_ = 0;

  std::uint64_t steps_ = 0;
  std::uint64_t total_step_ns_ = 0;
  std::uint64_t max_step_ns_ = 0;
  std::uint64_t late_resets_ = 0;
  FrameStats frame_stats_;  // --stats only
};

bool parse_u64(std::string_view value, std::uint64_t& out) {
  const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
  return ec == std::errc{} && end == value.data() + value.size();
}

}  // namespace

std::optional<AppOptions> parse_args(int argc, char** argv, std::string& message, int& exit_code) {
  AppOptions options;
  const auto usage_error = [&](const std::string& text) {
    message = text + "\n" + std::string(kUsage);
    exit_code = 2;
    return std::nullopt;
  };
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const bool has_value = i + 1 < argc;
    if (arg == "--help" || arg == "-h") {
      message = kUsage;
      exit_code = 0;
      return std::nullopt;
    }
    if (arg == "--version") {
      message = "mario-party-together " MPT_VERSION "\n";
      exit_code = 0;
      return std::nullopt;
    }
    if (arg == "--headless") {
      options.headless = true;
    } else if (arg == "--widescreen") {
      options.widescreen = true;
    } else if (arg == "--embed-save") {
      options.embed_save = true;
    } else if (arg == "--stats") {
      options.stats = true;
    } else if (arg == "--frames" && has_value) {
      std::uint64_t frames = 0;
      if (!parse_u64(argv[++i], frames)) return usage_error("--frames expects a non-negative integer");
      options.max_frames = frames;
    } else if (arg == "--seed" && has_value) {
      std::uint64_t seed = 0;
      if (!parse_u64(argv[++i], seed)) return usage_error("--seed expects a non-negative integer");
      options.seed = seed;
    } else if (arg == "--scale" && has_value) {
      std::uint64_t scale = 0;
      if (!parse_u64(argv[++i], scale) || scale < 1 || scale > 8) return usage_error("--scale expects 1 to 8");
      options.internal_scale = static_cast<std::uint32_t>(scale);
    } else if (arg == "--title" && has_value) {
      const std::optional<TitleId> title = parse_title_id(argv[++i]);
      if (!title) return usage_error("--title expects a title ID such as mp4");
      options.title = title;
    } else if (arg == "--dump" && has_value) {
      options.dump = std::filesystem::path(argv[++i]);
    } else if (arg == "--record" && has_value) {
      options.record = std::filesystem::path(argv[++i]);
    } else if (arg == "--replay" && has_value) {
      options.replay = std::filesystem::path(argv[++i]);
    } else if (arg == "--verify-replay" && has_value) {
      options.verify_replay = std::filesystem::path(argv[++i]);
    } else if (arg == "--test-unlock-all") {
      options.test_unlock_all = true;
    } else if (arg == "--user-dir" && has_value) {
      options.user_dir = std::filesystem::path(argv[++i]);
    } else if (arg == "--identify" && has_value) {
      options.identify_path = std::filesystem::path(argv[++i]);
    } else {
      return usage_error("Unknown or incomplete option: " + std::string(arg));
    }
  }
  const int modes = (options.title ? 1 : 0) + (options.replay ? 1 : 0) + (options.verify_replay ? 1 : 0);
  if (modes > 1) return usage_error("--title, --replay and --verify-replay are mutually exclusive");
  if (options.record && !options.title) return usage_error("--record needs --title");
  if (options.embed_save && !options.record) return usage_error("--embed-save needs --record");
  if (options.test_unlock_all && (options.record || options.replay || options.verify_replay)) {
    return usage_error("--test-unlock-all is for testing only and no replay can record it: "
                       "not with --record, --replay or --verify-replay");
  }
  return options;
}

int run(const AppOptions& options, const ShellTitles& titles, const OverlayFactory& make_overlay) {
  if (options.identify_path) return identify(*options.identify_path);
  if (options.verify_replay) return run_verify_replay(options, titles);

  if (options.headless) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
  }
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
    std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }
  std::string error;
  std::optional<UserDirs> dirs = user_dirs(options.user_dir, error);
  if (!dirs) {
    std::fprintf(stderr, "%s\n", error.c_str());
    SDL_Quit();
    return 1;
  }

  SDL_Window* window = nullptr;
  SDL_Renderer* renderer = nullptr;
  if (!SDL_CreateWindowAndRenderer("Mario Party Together", 1280, 720, SDL_WINDOW_RESIZABLE, &window, &renderer)) {
    std::fprintf(stderr, "Could not create window: %s\n", SDL_GetError());
    SDL_Quit();
    return 1;
  }
  SDL_SetRenderVSync(renderer, 0);  // the pacer sets the rate, not the display

  std::printf("Mario Party Together %s: SDL %d.%d.%d, video driver '%s', %zu title(s) registered\n", MPT_VERSION,
              SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_MICRO_VERSION, SDL_GetCurrentVideoDriver(), titles.size());

  int code = 0;
  {
    Shell shell(options, titles, std::move(*dirs), renderer);
    // The launcher exists only for a windowed live run: headless and replay runs never
    // create it (ADR 0010 §3.5). It is destroyed before the renderer.
    std::unique_ptr<IOverlay> overlay;
    if (make_overlay && !options.headless && !options.replay) {
      overlay = make_overlay(shell.ui_host(window));
      if (!overlay) std::fprintf(stderr, "ui: the launcher could not start; running without it\n");
      shell.set_overlay(overlay.get());
    }
    code = shell.start_from_options() ? shell.loop() : 1;
    shell.set_overlay(nullptr);
  }
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
  return code;
}

}  // namespace mpt::shell
