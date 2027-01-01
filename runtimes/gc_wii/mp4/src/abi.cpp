// The module side of include/mpt/mp4/game_abi.h: one MptMp4Game owns the SDK (with MusyX attached), the
// GX renderer, the disc and the user's main.dol, and runs the game's main loop as the SDK's root
// coroutine. Host-side state only: nothing here is game state, so this file is compiled without the
// game-data section header, and no pointer kept here reaches the arena or a registered state region.
#include "mpt/mp4/game_abi.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aram_checks.h"
#include "copy_trap.h"
#include "libco/libco.h"
#include "module_symbols.h"
#include "mpt/core/input.h"
#include "mpt/core/state.h"
#include "mpt/gc/digest.h"
#include "mpt/gc/file_source.h"
#include "mpt/gc/musyx_engine.h"
#include "mpt/gc/sdk.h"
#include "mpt/gx/renderer.h"
#include "mpt_gc/ar.h"
#include "mpt_mp4_port.h"
#include "mpt_mp4_reads.h"
#include "mpt_mp4_rel.h"
#include "state_frame.h"

#if defined(MPT_HUMEM_ASAN)
#include <sanitizer/asan_interface.h>
#endif

#ifndef MPT_MP4_BUILD_ID
#error "MPT_MP4_BUILD_ID must be defined by runtimes/gc_wii/mp4/CMakeLists.txt"
#endif
#ifndef MPT_MP4_MAIN_RAM_BYTES
#error "MPT_MP4_MAIN_RAM_BYTES comes from runtimes/gc_wii/mp4/layout.cmake"
#endif

static_assert(sizeof(MptMp4InputFrame) == sizeof(mpt::InputFrame), "MptMp4InputFrame mirrors mpt::InputFrame");
static_assert(sizeof(MptMp4Pad) == sizeof(mpt::PadState), "MptMp4Pad mirrors mpt::PadState");
static_assert(offsetof(MptMp4InputFrame, pads) == offsetof(mpt::InputFrame, pads));
static_assert(offsetof(MptMp4Pad, stick_x) == offsetof(mpt::PadState, stick_x));
static_assert(offsetof(MptMp4Pad, c_stick_y) == offsetof(mpt::PadState, c_stick_y));
static_assert(offsetof(MptMp4Pad, trigger_l) == offsetof(mpt::PadState, trigger_l));
static_assert(offsetof(MptMp4Pad, connected) == offsetof(mpt::PadState, connected));
static_assert(offsetof(MptMp4Pad, accel) == offsetof(mpt::PadState, accel));
static_assert(offsetof(MptMp4Pad, gyro) == offsetof(mpt::PadState, gyro));
static_assert(offsetof(MptMp4Pad, pointer_y) == offsetof(mpt::PadState, pointer_y));

namespace {
enum class Status : std::uint32_t { running = 0, halted = 1, faulted = 2 };
}  // namespace

struct MptMp4Game {
  // Boot settings, copied at create.
  std::string disc_root;
  std::string cache_dir;
  std::uint64_t seed = 0;
  std::uint32_t gameplay_flags = 0;  // determinism input: hashed and saved
  bool audio_output = true;
  std::uintptr_t arena_base = 0;
  bool copy_trap = false;
  bool debug_hooks = false;  // MPT_MP4_BOOT_DEBUG_HOOKS: test-only entries allowed (PR #48)
  bool note_module_hits = false;  // MPT_MP4_BOOT_DEBUG_NOTE_MODULE_HITS: debug_hash_items notes every hit
  // debug_perturb's last flip, restored by the next call with the same target (test only).
  std::uint32_t perturb_pending_target = 0;
  std::byte* perturb_pending = nullptr;

  std::unique_ptr<mpt::gc::DirectoryFileSource> files;
  std::vector<unsigned char> dol;  // the user's main.dol; the game gets copies of its blobs
  std::unique_ptr<mpt::gx::Renderer> renderer;
  mpt::gx::ObjectIdCounters boot_ids{};
  std::unique_ptr<mpt::gc::Sdk> sdk;

  // Soft resets (OSResetSystem) start a new SDK; frame numbers and the card's generation continue.
  std::uint64_t frame_base = 0;
  std::uint64_t generation_base = 0;
  std::uint32_t resets = 0;

  Status status = Status::running;
  std::string fault;

  // The last step's outputs, valid until the next step, load_state or destroy.
  mpt::gx::FrameImage image;
  std::vector<std::int16_t> audio;

  MptMp4ReportFn report = nullptr;
  void* report_user = nullptr;
};

namespace {

MptMp4Game* g_game = nullptr;

#if defined(_WIN32)
extern "C" std::uintptr_t __security_cookie;  // security_cookie.cpp
#endif

// The module's own symbol table (module_symbols.h), read once per process at the first create. Host
// side: never saved or hashed itself; it names what the state hash visits.
mpt::mp4::ModuleSymbols g_symbols;
bool g_symbols_loaded = false;
// libco.c's s_caller.sp (mpt_co_caller_sp_field): saved with the game data, never hashed.
std::uintptr_t g_caller_sp = 0;
std::size_t g_caller_sp_size = 0;

// SdkConfig::pointer_id: a stable ID for a pointer into the module (a function or a module data
// symbol, by name and offset), 0 for anything else.
std::uint64_t modulePointerId(const void* p) { return g_symbols_loaded ? g_symbols.idOf(p) : 0; }

// The game's data ranges and their names, which qualify the symbols in them.
std::vector<mpt::mp4::GameRange> gameRanges() {
  std::vector<mpt::mp4::GameRange> ranges;
  ranges.push_back({"core", reinterpret_cast<std::uintptr_t>(mpt_mp4_game_data_lo()),
                    reinterpret_cast<std::uintptr_t>(mpt_mp4_game_data_hi())});
  for (unsigned i = 0; i < mpt_mp4_rel_count; ++i) {
    const MptMp4RelInfo* rel = mpt_mp4_rel_table[i];
    ranges.push_back({rel->name, reinterpret_cast<std::uintptr_t>(rel->data_lo),
                      reinterpret_cast<std::uintptr_t>(rel->data_hi)});
  }
  return ranges;
}

// Loads the symbol table and checks that the game data ranges hold game state only (ADR 0008
// amendment after P1-16: a host C++ object there is moved out, as byteswap.cpp's was).
bool loadSymbols(std::string& error) {
  if (g_symbols_loaded) return true;
  if (!g_symbols.load(gameRanges(), error)) {
    error = "symbol table: " + error;
    return false;
  }
  // The calling context's saved stack pointer (libco.c's s_caller) is in the game data range, so it is
  // saved, but the symbol pass leaves it out (ADR 0002 rule 4, #111). It must lie inside one game data
  // symbol's bytes, or the mask would miss it.
  {
    const void* sp = nullptr;
    std::size_t sp_size = 0;
    mpt_co_caller_sp_field(&sp, &sp_size);
    const auto at = reinterpret_cast<std::uintptr_t>(sp);
    std::size_t holders = 0;
    for (const mpt::mp4::ModuleSymbol& sym : g_symbols.gameData())
      if (at >= sym.addr && at + sp_size <= sym.addr + sym.gap) ++holders;
    if (holders != 1) {
      error = "symbol table: the coroutine caller's stack pointer is not inside exactly one game data symbol";
      return false;
    }
    g_caller_sp = at;
    g_caller_sp_size = sp_size;
  }
#if defined(_WIN32)
  // The fixed /GS cookie (security_cookie.cpp, ADR 0014 rule 1) is module data outside every game data
  // range, so a state never carries it.
  for (const mpt::mp4::GameRange& range : gameRanges()) {
    const auto cookie = reinterpret_cast<std::uintptr_t>(&__security_cookie);
    if (cookie + sizeof __security_cookie > range.lo && cookie < range.hi) {
      error = "the stack guard cookie sits in the game data range " + range.name;
      return false;
    }
  }
#endif
  if (!g_symbols.hostSymbolsInGameData().empty()) {
    error = "a host C++ object sits in the game data range:";
    for (std::size_t i = 0; i < g_symbols.hostSymbolsInGameData().size() && i < 5; ++i)
      error += " " + g_symbols.hostSymbolsInGameData()[i];
    return false;
  }
  g_symbols_loaded = true;
  return true;
}

constexpr std::uint32_t kStateMagic = 0x4D503453;  // "MP4S": the module's trailer after the SDK state
// The blob's layout version (SaveState::format_version). Format 5 (ADR 0014 rules 2 and 4): dead stack
// scrubbed in the written copy, and a fixed-size fault text, so a build's states all have one size. Format
// 6 (ADR 0015, amendment for #189, item 7): the host's header gained the module file's SHA-256; the
// module's own layout is that of format 5.
constexpr std::uint32_t kStateFormat = 6;
constexpr std::size_t kFaultBytes = 512;  // the trailer's fault text: NUL-padded, longer text cut
                                                   // 4: the GX readback (projection, viewport) in the trailer

void setError(MptMp4Error* error, const std::string& message) {
  if (error == nullptr || error->struct_size < MPT_MP4_ERROR_SIZE_V1_0) return;
  std::snprintf(error->message, sizeof error->message, "%s", message.c_str());
}

void gameMain(void*) { mpt_mp4_game_main(); }

bool readFile(const std::filesystem::path& path, std::vector<unsigned char>& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  f.seekg(0, std::ios::end);
  const std::streamoff size = f.tellg();
  if (size <= 0) return false;
  out.resize(static_cast<std::size_t>(size));
  f.seekg(0);
  f.read(reinterpret_cast<char*>(out.data()), size);
  return static_cast<bool>(f);
}

// Memory outside the arena that holds game state: the game core's data and every REL's (ADR 0008 §10).
std::vector<std::span<std::byte>> gameStateRegions() {
  std::vector<std::span<std::byte>> regions;
  auto add = [&](unsigned char* lo, unsigned char* hi) {
    if (lo != nullptr && hi > lo)
      regions.emplace_back(reinterpret_cast<std::byte*>(lo), static_cast<std::size_t>(hi - lo));
  };
  add(mpt_mp4_game_data_lo(), mpt_mp4_game_data_hi());
  for (unsigned i = 0; i < mpt_mp4_rel_count; ++i) add(mpt_mp4_rel_table[i]->data_lo, mpt_mp4_rel_table[i]->data_hi);
  return regions;
}

// The module stays loaded for the process (ADR 0008, "Game module kept loaded for the process", point 3;
// host/src/module_loader.h), so every create must start from what a freshly loaded module holds. The
// game-visible module state is taken here once, at load, before any create and before any game code:
//  - the game core's writable data and every REL's (game_data.c and rel_loader.c keep the images;
//    boot() restores both, mpt_mp4_game_data_reset and mpt_mp4_rel_reset_all, and each REL link
//    restores that REL's again, as OSLink maps it afresh);
//  - MusyX's data and bss (MusyxEngine keeps its image and restores it at boot);
//  - the GX layer's object ID counters, which a game advances and the next create would otherwise
//    start from.
// The GX front end's game-visible state is cleared at every boot, and the SDK is created anew.
// Host-side state (aurora, Dawn, the CRT, the renderer) is not reset, except the one part of it that
// the game reads back: the projection and viewport in aurora's GX register shadow (mpt::gx::gx_readback;
// GXGetProjectionv and GXGetViewportv). boot() sets it to the load-time image, loadState to the state's,
// and state_hash covers it (docs/titles/mp4.md section 20, "GX readback"). Before this, a runtime on the
// kept module started from the previous runtime's values until the game's GXInit ran.
struct LoadImage {
  bool taken = false;
  mpt::gx::ObjectIdCounters object_ids{};
  std::array<std::byte, mpt::gx::kGxReadbackSize> gx_readback{};
};
LoadImage g_load_image;

bool takeLoadImage() {
  if (g_load_image.taken) return true;
  if (!mpt_mp4_game_data_reset()) return false;  // the first call keeps the image
  if (!mpt_mp4_rel_init()) return false;
  (void)mpt::gc::MusyxEngine::stateRegions();  // keeps MusyX's image
  g_load_image.object_ids = mpt::gx::object_id_counters();
  std::ranges::copy(mpt::gx::gx_readback(), g_load_image.gx_readback.begin());
  g_load_image.taken = true;
  return true;
}

// A fresh boot of the game: pristine game data, the DOL blobs, the session's gameplay options, a reset
// sound engine and renderer, and a new SDK on `card` (nullopt = a blank card).
bool boot(MptMp4Game& game, std::optional<mpt::SaveMedia> card, std::string& error) {
  game.sdk.reset();
  if (!mpt_mp4_game_data_reset()) {
    error = "out of memory for the game's pristine data";
    return false;
  }
  // Every REL's data and bss too: they are hashed and saved (gameStateRegions) whether or not the REL is
  // linked, so a runtime that boots on the kept module after a party would otherwise start from the
  // previous runtime's REL state (docs/titles/mp4.md section 11, "Every REL restored at boot").
  if (!mpt_mp4_rel_reset_all()) {
    error = "the overlay table has no pristine copies";
    return false;
  }
  char dol_error[256] = {};
  if (!mpt_mp4_dol_attach(game.dol.data(), game.dol.size(), dol_error, sizeof dol_error)) {
    error = std::string("disc: ") + dol_error;
    return false;
  }
  mpt_mp4_port_config = MptMp4PortConfig{};
  mpt_mp4_port_config.skip_boot_sequence = (game.gameplay_flags & MPT_MP4_BOOT_SKIP_BOOT_SEQUENCE) != 0;
  mpt_mp4_port_config.unlock_all_minigames = (game.gameplay_flags & MPT_MP4_BOOT_UNLOCK_ALL_MINIGAMES) != 0;
  mpt_mp4_port_config.unlock_bowsers_gnarly_party =
      (game.gameplay_flags & MPT_MP4_BOOT_UNLOCK_BOWSERS_GNARLY_PARTY) != 0;
  // Test only (M4-07): bits 8 and up of the gameplay word carry MptMp4BootConfig::test_start.
  {
    const std::uint32_t t = game.gameplay_flags >> 8;
    mpt_mp4_test_start_config(static_cast<int>(t & 0x3FFu), static_cast<int>((t >> 12) & 3u));
  }

  mpt::gx::set_object_id_counters(game.boot_ids);
  game.renderer->reset_for_load_state();
  if (game.copy_trap) mpt::mp4::copy_trap_forget();

  mpt::gc::SdkConfig sc;
  sc.seed = game.seed;
  sc.video = mpt::gc::VideoStandard::ntsc;
  sc.files = game.files.get();
  sc.card.game_code = {{'G', 'M', 'P', 'E'}};
  sc.card.maker_code = {{'0', '1'}};
  sc.card.image = std::move(card);
  // MP4's I/O callback mode (P1-16 audit, mp4.md section 14): before return. armem.c spins on
  // `while (HuARDMACheck());` right after ARQPostRequest with no SDK call in the loop, so a callback
  // left for the next call boundary would never run.
  sc.io_callbacks_before_return = true;
  // Party Board's TARGET_PC heaps are four times the console's (malloc.c, 64-bit structures): a build
  // constant (layout.cmake, part of the build ID), and an OSAlloc failure is a fault (PR #44).
  sc.main_ram_bytes = MPT_MP4_MAIN_RAM_BYTES;
  sc.fault_on_alloc_failure = true;
  sc.arena_base = game.arena_base;
  sc.audio_engine = mpt::gc::MusyxEngine::engine();
  sc.audio_output = game.audio_output;
  sc.state_regions = mpt::gc::MusyxEngine::stateRegions();
  // The GX front end's game-visible state (the draw-sync callback): saved with the state, cleared here.
  mpt::gx::reset_game_visible_state();
  // The GX readback (projection, viewport) as a freshly loaded module holds it; saved in the trailer.
  std::ranges::copy(g_load_image.gx_readback, mpt::gx::gx_readback().begin());
  sc.state_regions.push_back(mpt::gx::game_visible_state());
  sc.pointer_id = &modulePointerId;  // stable function and module-data IDs in the SDK's manifest
  // msm's ARAM region takes no DMA in either direction (ADR 0008, "Gate status after the writer fixes",
  // point 3; aram_checks.h): the SDK faults the step with "ARAM msm region: ...".
  {
    const mpt::mp4::AramRange msm = mpt::mp4::msmRegion(AR_RESERVED_BYTES /* ARGetBaseAddress() */,
                                                        mpt_mp4_armem_floor());
    sc.aram_guards.push_back({msm.begin, msm.end, mpt::mp4::kMsmRegionLabel});
  }
  for (auto r : gameStateRegions()) sc.state_regions.push_back(r);

  mpt::gc::MusyxEngine::reset();
  mpt::Result r = mpt::gc::Sdk::create(sc, &gameMain, nullptr, game.sdk);
  if (!r) {
    error = "sdk: " + r.error();
    return false;
  }
  game.sdk->setReportSink([g = &game](const char* text) {
    if (g->report != nullptr) g->report(g->report_user, text);
  });
  return true;
}

MptMp4Status create(const MptMp4BootConfig* in, MptMp4Game** out, MptMp4Error* error) {
  if (out == nullptr || in == nullptr) {
    setError(error, "create: missing arguments");
    return MPT_MP4_ERR_ARGUMENT;
  }
  *out = nullptr;
  if (in->struct_size < MPT_MP4_BOOT_CONFIG_SIZE_V1_0) {
    setError(error, "create: MptMp4BootConfig is shorter than v1.0");
    return MPT_MP4_ERR_VERSION;
  }
  MptMp4BootConfig config{};  // fields past the caller's struct_size keep their v1.0 defaults
  std::memcpy(&config, in, std::min<std::size_t>(in->struct_size, sizeof config));
  if (config.abi_version != MPT_MP4_ABI_VERSION) {
    setError(error, "create: unsupported ABI version");
    return MPT_MP4_ERR_VERSION;
  }
  if (config.disc_root == nullptr) {
    setError(error, "create: no disc_root");
    return MPT_MP4_ERR_ARGUMENT;
  }
  if (g_game != nullptr) {
    setError(error, "create: a game already exists in this process");
    return MPT_MP4_ERR_BUSY;
  }
  auto game = std::make_unique<MptMp4Game>();
  game->disc_root = config.disc_root;
  if (config.cache_dir != nullptr) game->cache_dir = config.cache_dir;
  game->seed = config.seed;
  game->gameplay_flags = config.flags & MPT_MP4_BOOT_GAMEPLAY_MASK;
  // Test only (M4-07): a direct minigame start joins the hashed, saved gameplay word above the flags.
  // Zero for every normal boot, so the word, the state hash and saved states are as before.
  if (config.test_start != 0) {
    const std::uint32_t minigame = config.test_start & 0x3FFu;
    if (minigame < 401 || minigame > 499 || (config.test_start & ~0x33FFu) != 0) {
      setError(error, "create: test_start is not a minigame number with a focus player");
      return MPT_MP4_ERR_ARGUMENT;
    }
    game->gameplay_flags |= (config.test_start & 0x33FFu) << 8;
  }
  game->audio_output = config.audio_output != 0;
  game->arena_base = config.arena_base;

  std::string why;
  // UTF-8 bytes to a path (u8path is deprecated in C++20).
  const std::filesystem::path root{
      std::u8string(reinterpret_cast<const char8_t*>(game->disc_root.data()), game->disc_root.size())};
  game->files = mpt::gc::DirectoryFileSource::open(root, why);
  if (!game->files) {
    setError(error, "disc: " + why);
    return MPT_MP4_ERR_DISC;
  }
  if (!readFile(root / "sys" / "main.dol", game->dol)) {
    setError(error, "disc: cannot read sys/main.dol");
    return MPT_MP4_ERR_DISC;
  }
  if (!g_load_image.taken || !mpt_mp4_rel_init()) {
    setError(error, "out of memory for the overlay table");
    return MPT_MP4_ERR_SDK;
  }
  // As a freshly loaded module (takeLoadImage): the renderer and the boot take their IDs from here.
  mpt::gx::set_object_id_counters(g_load_image.object_ids);
  if (!loadSymbols(why)) {
    setError(error, why);
    return MPT_MP4_ERR_SDK;
  }

  const bool gpu = config.video_backend == MPT_MP4_VIDEO_GPU;
  if (gpu != mpt::gx::renderer_draws()) {
    setError(error, gpu ? "this module was built with the null GX backend" : "this module was built with a GPU GX backend");
    return MPT_MP4_ERR_BACKEND;
  }
  mpt::gx::RendererConfig rc;
  rc.internal_scale = std::max<std::uint32_t>(1, config.internal_scale);
  rc.cache_dir = game->cache_dir;
  game->renderer = mpt::gx::create_renderer(rc, why);
  if (!game->renderer) {
    setError(error, "renderer: " + why);
    return MPT_MP4_ERR_SDK;
  }
  game->boot_ids = mpt::gx::object_id_counters();

  std::optional<mpt::SaveMedia> card;
  if (config.save_media != nullptr) {
    if (config.save_media_format != mpt::gc::Sdk::card_image_format_version()) {
      setError(error, "save media: unsupported card image format");
      return MPT_MP4_ERR_ARGUMENT;
    }
    mpt::SaveMedia media;
    media.format_version = config.save_media_format;
    media.data.resize(config.save_media_size);
    std::memcpy(media.data.data(), config.save_media, config.save_media_size);
    card = std::move(media);
  }
  game->debug_hooks = (config.flags & MPT_MP4_BOOT_DEBUG_HOOKS) != 0;
  game->note_module_hits = (config.flags & MPT_MP4_BOOT_DEBUG_NOTE_MODULE_HITS) != 0;
  if ((config.flags & MPT_MP4_BOOT_DEBUG_COPY_TRAP) != 0) {
    mpt::mp4::copy_trap_enable();
    game->copy_trap = true;
  }
  if (!boot(*game, std::move(card), why)) {
    if (game->copy_trap) mpt::mp4::copy_trap_disable();
    mpt_mp4_dol_detach();
    setError(error, why);
    return why.rfind("disc:", 0) == 0 ? MPT_MP4_ERR_DISC : MPT_MP4_ERR_SDK;
  }
  g_game = game.release();
  *out = g_game;
  return MPT_MP4_OK;
}

void destroy(MptMp4Game* game) {
  if (game == nullptr || game != g_game) return;
  if (game->copy_trap) mpt::mp4::copy_trap_disable();
  game->sdk.reset();
  game->renderer.reset();
  mpt_mp4_dol_detach();
  delete game;
  g_game = nullptr;
}

std::int16_t foldStick(std::int16_t v) { return v == -32768 ? static_cast<std::int16_t>(-32767) : v; }

void setFault(MptMp4Game& game, Status status, std::string message) {
  game.status = status;
  game.fault = std::move(message);
}

// OSResetSystem: reboot on the same card. Deterministic: the new SDK starts from the same seed.
void softReset(MptMp4Game& game) {
  mpt::SaveMedia card = game.sdk->saveMedia();
  game.frame_base += game.sdk->frame();
  game.generation_base += game.sdk->saveMediaGeneration();
  ++game.resets;
  std::string why;
  if (!boot(game, std::move(card), why)) setFault(game, Status::faulted, "soft reset: " + why);
}

MptMp4StepResult result(const MptMp4Game& game) {
  switch (game.status) {
    case Status::running: return MPT_MP4_STEP_RUNNING;
    case Status::halted: return MPT_MP4_STEP_HALTED;
    case Status::faulted: break;
  }
  return MPT_MP4_STEP_FAULTED;
}

// HuARMalloc's in-use ARAM blocks (Party Board patch 0030), each as its ARAM address and bytes, in
// address order. ADR 0008, "Gate status after the implementation", finding 2: they are game state (cached
// data dirs, DMA'd from main RAM and read from disc), hashed with the SDK's ARAlloc range, every byte
// once. A block is clipped to ARAM above the ARAlloc top and below ARAM's end; aramAlias() faults the run
// before a clip could matter.
constexpr std::int32_t kArmemBlocksMax = 64;  // armem.c's ARMEM_BLOCK_MAX
struct ArmemBlock {
  std::uint32_t addr;
  std::span<const std::byte> bytes;
};
std::vector<ArmemBlock> armemBlocks(const MptMp4Game& game) {
  std::uint32_t addr[kArmemBlocksMax], size[kArmemBlocksMax];
  const std::int32_t n = std::min(mpt_mp4_armem_in_use(addr, size, kArmemBlocksMax), kArmemBlocksMax);
  const std::span<std::byte> aram = game.sdk->aram();
  const std::uint64_t top = game.sdk->aramInUse().size();
  std::vector<ArmemBlock> out;
  std::uint64_t done = top;  // bytes below this are hashed already
  for (std::int32_t i = 0; i < n; ++i) {
    const std::uint64_t from = std::max<std::uint64_t>(addr[i], done);
    const std::uint64_t to = std::min<std::uint64_t>(std::uint64_t{addr[i]} + size[i], aram.size());
    if (from >= to) continue;
    out.push_back({addr[i], std::span<const std::byte>(aram.data() + from, to - from)});
    done = to;
  }
  return out;
}

// The ARAM alias check (finding 2, aram_checks.h): HuARMalloc's blocks above the SDK's ARAlloc range,
// at or above HU_AMEM_BASE and apart from each other. Empty when they are; a fault otherwise.
std::string aramAlias(const MptMp4Game& game) {
  std::uint32_t addr[kArmemBlocksMax], size[kArmemBlocksMax];
  const std::int32_t n = mpt_mp4_armem_in_use(addr, size, kArmemBlocksMax);
  return mpt::mp4::aramAliasCheck(addr, size, n, kArmemBlocksMax, mpt_mp4_armem_floor(),
                                  game.sdk->aramInUse().size(), game.sdk->aram().size());
}

#if defined(MPT_HUMEM_ASAN)
// AddressSanitizer builds (issue #111): HuMem's redzones are live only while game code runs. They are
// rebuilt from the heaps' block chains when a step starts, which also covers a load_state since the
// last step, and lifted from every heap when it ends. Everything between steps (state hash, save and
// load, reset, the reads and the lane's own arena access) handles game memory as plain bytes.
class HumemRedzones {
 public:
  // The walk reads headers, so the ranges are collected first and applied after it.
  HumemRedzones() {
    struct Range {
      void* lo;
      std::size_t size;
      int poison;
    };
    std::vector<Range> ranges;
    mpt_mp4_humem_asan_layout(
        [](void* user, void* lo, std::size_t size, int poison) {
          static_cast<std::vector<Range>*>(user)->push_back(Range{lo, size, poison});
        },
        &ranges);
    for (const Range& r : ranges) {
      if (r.poison) {
        __asan_poison_memory_region(r.lo, r.size);
      } else {
        __asan_unpoison_memory_region(r.lo, r.size);
      }
    }
  }
  ~HumemRedzones() {
    void* lo = nullptr;
    std::size_t size = 0;
    for (int heap = 0; mpt_mp4_heap_extent(heap, &lo, &size) != 0; ++heap) {
      if (lo != nullptr && size != 0) __asan_unpoison_memory_region(lo, size);
    }
  }
  HumemRedzones(const HumemRedzones&) = delete;
  HumemRedzones& operator=(const HumemRedzones&) = delete;
};
#endif

MptMp4StepResult step(MptMp4Game* game, const MptMp4InputFrame* input) {
  if (game == nullptr || input == nullptr) return MPT_MP4_STEP_FAULTED;
  game->audio.clear();
  game->perturb_pending = nullptr;
  if (game->status != Status::running) return result(*game);
  if (input->frame < game->frame_base) {
    setFault(*game, Status::faulted, "step: input frame is before the current frame");
    return result(*game);
  }
  mpt::InputFrame frame;
  std::memcpy(&frame, input, sizeof frame);
  frame.frame = input->frame - game->frame_base;
  for (auto& pad : frame.pads) {
    pad.stick_x = foldStick(pad.stick_x);
    pad.stick_y = foldStick(pad.stick_y);
    pad.c_stick_x = foldStick(pad.c_stick_x);
    pad.c_stick_y = foldStick(pad.c_stick_y);
  }
  game->renderer->begin_frame();
  if (game->copy_trap) mpt::mp4::copy_trap_arm();
#if defined(MPT_HUMEM_ASAN)
  std::optional<HumemRedzones> redzones(std::in_place);
#endif
  const mpt::gc::StepStatus status = game->sdk->stepFrame(frame);
#if defined(MPT_HUMEM_ASAN)
  redzones.reset();
#endif
  std::string violation;
  if (game->copy_trap) {
    mpt::mp4::copy_trap_disarm();
    violation = mpt::mp4::copy_trap_take_violation();
  }
  // A fault in the middle of a draw must not stop the process here: a state load can still bring the game
  // back (issue #202).
  mpt::gx::finish_frame(*game->renderer, status == mpt::gc::StepStatus::running, &game->image);
  game->audio = game->sdk->takeAudio();
  if (!violation.empty()) {
    setFault(*game, Status::faulted, violation);
  } else if (status == mpt::gc::StepStatus::reset_requested) {
    softReset(*game);
  } else if (status == mpt::gc::StepStatus::halted) {
    setFault(*game, Status::halted, "the game's main loop returned");
  } else if (status == mpt::gc::StepStatus::faulted) {
    setFault(*game, Status::faulted, game->sdk->fault());
  }
  if (game->status == Status::running) {
    if (std::string alias = aramAlias(*game); !alias.empty()) setFault(*game, Status::faulted, std::move(alias));
  }
  return result(*game);
}

std::uint64_t frame(const MptMp4Game* game) { return game ? game->frame_base + game->sdk->frame() : 0; }
const char* fault(const MptMp4Game* game) { return game ? game->fault.c_str() : ""; }

void frameRate(const MptMp4Game* game, MptMp4FrameRate* out) {
  if (game == nullptr || out == nullptr) return;
  const mpt::FrameRate fr = game->sdk->frameRate();
  out->numerator = fr.numerator;
  out->denominator = fr.denominator;
}

void hashBytes(void* user, const void* data, std::size_t size) {
  static_cast<mpt::StateHasher*>(user)->update({static_cast<const std::byte*>(data), size});
}

// Raw memory goes through the fast digest; its size goes in too, so moving bytes between ranges
// changes the hash.
void hashRange(mpt::StateHasher& h, std::span<const std::byte> bytes) {
  h.update_u64(bytes.size());
  h.update_u64(mpt::gc::memoryDigest(bytes));
}
void digestBytes(void* user, const void* data, std::size_t size) {
  hashRange(*static_cast<mpt::StateHasher*>(user), {static_cast<const std::byte*>(data), size});
}

// The memory part of MP4's hash manifest (P1-16): what a save state carries, less free heap space.
//  - The game core's and every REL's data range (gameStateRegions).
//  - Main RAM: each allocated OSAlloc block; a block holding a HuMem heap is walked instead and
//    only its allocated HuMem blocks count; main RAM outside the OS heaps counts in full.
//  - ARAM below the ARAlloc top, and HuARMalloc's in-use blocks above it (each ARAM byte once).
// Floats in these ranges are hashed as raw bits: within one build and platform the game's NaN bits
// are as deterministic as everything else (docs/titles/mp4.md §20 on ADR 0008's NaN rule).
void hashMemory(const MptMp4Game& game, mpt::StateHasher& h) {
  h.update_u64(0x4D50'344D'454D'0001ull);  // "MP4MEM", manifest part version 1
  for (const std::span<std::byte>& region : gameStateRegions()) hashRange(h, region);
  std::uint64_t broken = 0;
  game.sdk->forEachHashedRamRange([&](const mpt::gc::Sdk::RamRange& r) {
    h.update_u64(mpt::gc::hashGamePointer(r.bytes.data()));
    if (r.data != nullptr) {
      const int humem = mpt_mp4_hash_humem_heap(r.data, &hashBytes, &digestBytes, &h);
      if (humem == 1) {
        hashRange(h, r.bytes.first(r.bytes.size() - r.data_size));  // the OSAlloc header
        return;
      }
      if (humem < 0) ++broken;  // a corrupt HuMem chain: hash the whole block instead
    }
    hashRange(h, r.bytes);
  });
  h.update_u64(broken);
  hashRange(h, game.sdk->aramInUse());
  for (const ArmemBlock& b : armemBlocks(game)) {  // HuARMalloc's in-use blocks (patch 0030)
    h.update_u64(b.addr);
    hashRange(h, b.bytes);
  }
}

// The module's own fields: determinism inputs and status. Presentation and debug settings never
// reach a hash.
void hashManifestFields(const MptMp4Game& game, mpt::StateHasher& h) {
  h.update_u64(game.gameplay_flags);
  h.update_u64(game.frame_base);
  h.update_u64(game.generation_base);
  h.update_u64(game.resets);
  h.update_u64(static_cast<std::uint64_t>(game.status));
}

// The deep hash (ADR 0008 section 9, amendment after P1-16 hash coverage): P1-16's raw-memory hash.
// Same build, same platform only: debug_deep_hash and the E4 coverage oracle.
std::uint64_t deepHash(const MptMp4Game& game) {
  mpt::StateHasher h;
  hashManifestFields(game, h);
  game.sdk->hashState(h);  // includes the attached sound engine
  mpt_mp4_hash_game(&hashBytes, &h);
  hashMemory(game, h);
  hashRange(h, mpt::gx::game_visible_state());  // the GX front end's game-visible state, raw
  hashRange(h, mpt::gx::gx_readback());          // the projection and viewport the game reads back, raw
  return h.digest();
}

// ---- The cross-platform state hash (ADR 0008 section 8 and its amendment after P1-16) ------------
//
// Untyped memory is digested as 64-bit words, each canonicalized first. Canonicalizing can only merge
// values, never split them:
//  - a word inside the SDK arena becomes a tagged arena offset;
//  - a word inside the module (ModuleSymbols::canonical, ADR 0008 "Module words: a safe rule must not
//    depend on layout"), because the DLL and the .so lay the module out differently: in code, only an
//    exact function start becomes its function's name; in data and read-only data, the symbol by name
//    and offset, or a string literal by its text. Every other module word (code interiors, padding,
//    headers, gaps) is hashed raw: the base (layout.cmake) makes such a false match improbable;
//  - the default NaNs hash as one value each (ADR 0008, NaN rule for untyped memory, PR #56): an f32
//    half 0xFFC00000 becomes 0x7FC00000, and an aligned f64 word 0xFFF8000000000000 becomes
//    0x7FF8000000000000, so both f64 default NaNs give the same value. Every other bit pattern stays
//    exact. Merging every NaN bit pattern, as typed fields do (update_f32/update_f64), would merge every
//    s32 from -1 to -8388607 in untyped words, so the untyped rule is never widened: a NaN difference
//    found between platforms becomes a typed-entry candidate for architect (docs/titles/mp4.md 20).
std::uint64_t splitmix(std::uint64_t x) {
  x ^= x >> 30;
  x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 27;
  x *= 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x;
}

// How many words each rule changed, for debug_hash_items (a false module-pointer match shows up here).
struct CanonCounts {
  std::uint64_t arena = 0, module_symbol = 0, module_text = 0, module_cxx = 0, module_unknown = 0;
  std::uint64_t nan32 = 0, nan64 = 0;
  // Module words hashed raw, counted but not changed: a code word that is not a function start (most
  // likely an integer pair; expected 0 at the module base of layout.cmake), and a module word in no
  // section. And a module address at 4 mod 8, which no rule sees, so it hashes raw too.
  std::uint64_t module_code_interior = 0, module_raw = 0, module_misaligned = 0;
  // Where the walk is (a symbol or a range), and what each C++, unknown, raw or code-interior module
  // hit pointed at: diagnostics for names that differ between platforms. With all_notes
  // (MPT_MP4_BOOT_DEBUG_NOTE_MODULE_HITS), every module hit, symbol and text ones included.
  std::string where;
  bool all_notes = false;
  std::vector<std::string> notes;
};

struct Canon {
  std::uint64_t arena_lo = 0, arena_size = 0;
  std::uint64_t module_lo = 0, module_size = 0;
  const mpt::mp4::ModuleSymbols* symbols = nullptr;
  CanonCounts* counts = nullptr;  // debug_hash_items only

  static constexpr std::uint64_t kArenaTag = 0xA7E4'0000'0000'0000ull;  // arena offsets are below 2^40
  static constexpr std::uint32_t kNan32 = 0x7FC0'0000u;
  static constexpr std::uint64_t kNan64 = 0x7FF8'0000'0000'0000ull;

  // A superset of the words slow() may change, in three compares: the fixed arena and module bases sit
  // at 0x4000'0000'0000 and 0x5B97'9E3C'0000 (layout.cmake), so their high halves lie in
  // [0x4000, 0x6000) (the module's is 0x5B97 throughout: the host refuses an image that crosses a
  // 4 GiB boundary); a high half of 0xFFC00000 or 0xFFF80000 (OR 0x00380000 gives 0xFFF80000 for both);
  // a low half of 0xFFC00000. canonFor() checks that the live ranges stay inside that window.
  static bool special(std::uint64_t w) {
    const std::uint32_t lo = static_cast<std::uint32_t>(w), hi = static_cast<std::uint32_t>(w >> 32);
    return (hi - 0x4000u < 0x2000u) | ((hi | 0x0038'0000u) == 0xFFF8'0000u) | (lo == 0xFFC0'0000u);
  }
  std::uint64_t operator()(std::uint64_t w) const { return special(w) ? slow(w) : w; }
  std::uint64_t slow(std::uint64_t w) const {
    if (w - arena_lo < arena_size) {
      if (counts != nullptr) ++counts->arena;
      return kArenaTag | (w - arena_lo);
    }
    if (w - module_lo < module_size) {
      mpt::mp4::PointerClass cls;
      const std::uint64_t v = symbols->canonical(static_cast<std::uintptr_t>(w), &cls);
      if (counts != nullptr) {
        const char* kind = nullptr;  // a note for this hit, if any
        switch (cls) {
          case mpt::mp4::PointerClass::symbol:
            ++counts->module_symbol;
            if (counts->all_notes) kind = "symbol";
            break;
          case mpt::mp4::PointerClass::text:
            ++counts->module_text;
            if (counts->all_notes) kind = "text";
            break;
          case mpt::mp4::PointerClass::code_interior:
            ++counts->module_code_interior;
            kind = "code_interior";
            break;
          case mpt::mp4::PointerClass::raw:
            ++counts->module_raw;
            kind = "raw";
            break;
          case mpt::mp4::PointerClass::cxx:
            ++counts->module_cxx;
            kind = "cxx";
            break;
          case mpt::mp4::PointerClass::unknown:
            ++counts->module_unknown;
            kind = "unknown";
            break;
        }
        if (kind != nullptr) {
          // A word hashed raw or as the sentinel also shows its value: most likely an integer pair.
          char word[24] = "";
          if (mpt::mp4::isRaw(cls) || cls == mpt::mp4::PointerClass::unknown)
            std::snprintf(word, sizeof word, " (0x%016llx)", static_cast<unsigned long long>(w));
          counts->notes.push_back(std::string(kind) + " " + counts->where + " -> " +
                                  symbols->nameAt(static_cast<std::uintptr_t>(w)) + word);
        }
      }
      // A raw class: v is w itself (the word is hashed as it is).
      return mpt::mp4::isRaw(cls) ? w : v;
    }
    if (w == 0xFFF8'0000'0000'0000ull) {
      if (counts != nullptr) ++counts->nan64;
      return kNan64;
    }
    std::uint32_t lo = static_cast<std::uint32_t>(w), hi = static_cast<std::uint32_t>(w >> 32);
    if (counts != nullptr) counts->nan32 += (lo == 0xFFC0'0000u ? 1u : 0u) + (hi == 0xFFC0'0000u ? 1u : 0u);
    if (lo == 0xFFC0'0000u) lo = kNan32;
    if (hi == 0xFFC0'0000u) hi = kNan32;
    return (std::uint64_t{hi} << 32) | lo;
  }
  // debug_hash_items only: notes each module address at offset 4 mod 8 in [b, b + n), where the
  // canonical words (taken from b) cannot see it. counts->where names the range for the note.
  void noteMisaligned(const std::byte* b, std::size_t n) const {
    if (counts == nullptr) return;
    for (std::size_t i = 4; i + 8 <= n; i += 8) {
      std::uint64_t w;
      std::memcpy(&w, b + i, 8);
      if (w - module_lo >= module_size) continue;
      ++counts->module_misaligned;
      char off[24];
      std::snprintf(off, sizeof off, "+0x%zx", i);
      counts->notes.push_back("misaligned " + counts->where + off + " -> " +
                              symbols->nameAt(static_cast<std::uintptr_t>(w)));
    }
  }
};

Canon canonFor(const MptMp4Game& game) {
  Canon c;
  c.arena_lo = reinterpret_cast<std::uintptr_t>(game.sdk->arenaBase());
  c.arena_size = game.sdk->arenaSize();
  c.module_lo = g_symbols.base();
  c.module_size = g_symbols.end() - g_symbols.base();
  c.symbols = &g_symbols;
  // special()'s window: both ranges must lie in [0x4000'0000'0000, 0x6000'0000'0000).
  const auto inside = [](std::uint64_t lo, std::uint64_t size) {
    return size == 0 || ((lo >> 44) - 4u < 2u && ((lo + size - 1) >> 44) - 4u < 2u);
  };
  // Outside it (only with arena_base 0, which the runtime never passes) a range is left raw: still
  // deterministic on one platform, never a wrong merge.
  if (!inside(c.arena_lo, c.arena_size)) c.arena_size = 0;
  if (!inside(c.module_lo, c.module_size)) c.module_size = 0;
  return c;
}

// A range of untyped memory: its size and its canonical digest.
void hashCanonRange(mpt::StateHasher& h, std::span<const std::byte> bytes, const Canon& c) {
  c.noteMisaligned(bytes.data(), bytes.size());
  h.update_u64(bytes.size());
  h.update_u64(mpt::gc::memoryDigestWords(bytes, c));
}

std::string hex32(std::uint64_t v) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "0x%08llx", static_cast<unsigned long long>(v));
  return buf;
}

struct CanonSink {
  mpt::StateHasher* h;
  const Canon* canon;
};
// Header fields and stack records: whole words canonicalized (a record's entry is a function).
void canonFields(void* user, const void* data, std::size_t size) {
  const auto* sink = static_cast<const CanonSink*>(user);
  const auto* b = static_cast<const unsigned char*>(data);
  std::size_t i = 0;
  for (; i + 8 <= size; i += 8) {
    std::uint64_t w;
    std::memcpy(&w, b + i, 8);
    sink->h->update_u64((*sink->canon)(w));
  }
  if (i < size) sink->h->update({reinterpret_cast<const std::byte*>(b + i), size - i});
}
void canonMemory(void* user, const void* data, std::size_t size) {
  const auto* sink = static_cast<const CanonSink*>(user);
  if (sink->canon->counts != nullptr && g_game != nullptr)
    sink->canon->counts->where = "humem block " + hex32(static_cast<std::uint64_t>(
                                     static_cast<const std::byte*>(data) - g_game->sdk->arenaBase()));
  hashCanonRange(*sink->h, {static_cast<const std::byte*>(data), size}, *sink->canon);
}

// debug_hash_items (ABI v1.3): each part of state_hash with its own digest, in hash order, so two
// platforms' lists can be diffed to the symbol or range that differs. Null in a normal hash.
struct Items {
  MptMp4HashItemFn fn = nullptr;
  void* user = nullptr;
  void operator()(const std::string& name, std::uint64_t size, std::uint64_t digest) const {
    if (fn != nullptr) fn(user, name.c_str(), size, digest);
  }
};

// Globals by symbol: every game data symbol in name order, so section layout does not matter. A
// symbol's bytes run to the next symbol; they are canonicalized as words from the symbol's start and
// trailing zeros are dropped, so alignment padding (always zero in these ranges, which are restored
// from their load-time image) never counts. Static symbols of one name in one range are combined
// order-free, because the two linkers need not order archive members alike.
std::uint64_t hashGameSymbols(const Canon& c, const Items* items) {
  static std::vector<std::byte> scratch;  // host side, reused between calls
  static std::vector<std::uint64_t> out;
  out.clear();
  const std::vector<mpt::mp4::ModuleSymbol>& syms = g_symbols.gameData();
  for (std::size_t i = 0; i < syms.size();) {
    std::uint64_t acc = 0, bytes = 0;
    std::size_t j = i;
    for (; j < syms.size() && syms[j].id == syms[i].id; ++j) {
      const mpt::mp4::ModuleSymbol& s = syms[j];
      if (c.counts != nullptr) c.counts->where = "sym " + s.name;
      scratch.resize(static_cast<std::size_t>(s.gap));
      std::memcpy(scratch.data(), reinterpret_cast<const void*>(s.addr), scratch.size());
      mpt::mp4::zeroOverlap(s.addr, scratch, g_caller_sp, g_caller_sp_size);
      c.noteMisaligned(scratch.data(), scratch.size());
      for (std::size_t k = 0; k + 8 <= scratch.size(); k += 8) {
        std::uint64_t w;
        std::memcpy(&w, scratch.data() + k, 8);
        w = c(w);
        std::memcpy(scratch.data() + k, &w, 8);
      }
      std::size_t n = scratch.size();
      while (n > 0 && scratch[n - 1] == std::byte{0}) --n;
      acc += splitmix(mpt::gc::memoryDigest({scratch.data(), n}) ^ n);
      bytes += n;
    }
    out.push_back(syms[i].id);
    out.push_back(acc);
    out.push_back(j - i);
    if (items != nullptr) (*items)("sym " + syms[i].name, bytes, acc);
    i = j;
  }
  mpt::StateHasher h;
  h.update_u64(out.size());
  h.update_u64(mpt::gc::memoryDigest(std::as_bytes(std::span(out))));
  return h.digest();
}

// Heap blocks and the rest of main RAM, as hashMemory walks them, and ARAM in use; every range is
// canonicalized. Blocks are visited in address order, which for two builds that make the same
// allocations with the same sizes is the same permutation of allocation order; a build whose sizes
// differ already splits on every pointer's arena offset.
std::uint64_t hashMemoryXplat(const MptMp4Game& game, const Canon& c, const Items* items) {
  mpt::StateHasher h;
  h.update_u64(0x4D50'3458'504C'0001ull);  // "MP4XPL", manifest part version 1
  std::uint64_t broken = 0;
  const std::byte* arena = game.sdk->arenaBase();
  game.sdk->forEachHashedRamRange([&](const mpt::gc::Sdk::RamRange& r) {
    mpt::StateHasher part;
    CanonSink sink{&part, &c};
    part.update_u64(mpt::gc::hashGamePointer(r.bytes.data()));
    const char* kind = "ram";
    bool done = false;
    if (c.counts != nullptr)
      c.counts->where = "range " + hex32(static_cast<std::uint64_t>(r.bytes.data() - arena));
    if (r.data != nullptr) {
      kind = "block";
      const int humem = mpt_mp4_hash_humem_heap(r.data, &canonFields, &canonMemory, &sink);
      if (humem == 1) {
        kind = "humem";
        hashCanonRange(part, r.bytes.first(r.bytes.size() - r.data_size), c);  // the OSAlloc header
        done = true;
      } else if (humem < 0) {
        kind = "broken";
        ++broken;
      }
    }
    if (!done) hashCanonRange(part, r.bytes, c);
    const std::uint64_t d = part.digest();
    h.update_u64(d);
    if (items != nullptr)
      (*items)(std::string(kind) + " " + hex32(static_cast<std::uint64_t>(r.bytes.data() - arena)), r.bytes.size(), d);
  });
  h.update_u64(broken);
  mpt::StateHasher aram;
  if (c.counts != nullptr) c.counts->where = "aram";
  hashCanonRange(aram, game.sdk->aramInUse(), c);
  h.update_u64(aram.digest());
  if (items != nullptr) (*items)("aram", game.sdk->aramInUse().size(), aram.digest());
  // HuARMalloc's in-use blocks in address order, each by its ARAM address (an emulated-ARAM offset, the
  // same on every platform) and its canonical words. Free ARAM is left out.
  mpt::StateHasher armem;
  std::uint64_t armem_bytes = 0;
  for (const ArmemBlock& b : armemBlocks(game)) {
    if (c.counts != nullptr) c.counts->where = "armem " + hex32(b.addr);
    armem.update_u64(b.addr);
    hashCanonRange(armem, b.bytes, c);
    armem_bytes += b.bytes.size();
  }
  h.update_u64(armem.digest());
  if (items != nullptr) (*items)("armem", armem_bytes, armem.digest());
  return h.digest();
}

// The GX readback (GXGetProjectionv, GXGetViewportv) as typed values: the projection type, then the six
// projection and six viewport floats through update_f32 (ADR 0008, NaN rule for typed fields).
void hashGxReadback(mpt::StateHasher& h) {
  const std::span<const std::byte, mpt::gx::kGxReadbackSize> r = mpt::gx::gx_readback();
  std::uint32_t type = 0;
  std::memcpy(&type, r.data(), sizeof type);
  h.update_u64(type);
  for (std::size_t at = 4; at < r.size(); at += 4) {
    float f = 0;
    std::memcpy(&f, r.data() + at, sizeof f);
    h.update_f32(f);
  }
}

// state_hash: the digests of its parts, in this order.
std::uint64_t crossPlatformHash(const MptMp4Game& game, const Items* items) {
  CanonCounts counts;
  Canon c = canonFor(game);
  if (items != nullptr) {
    c.counts = &counts;
    counts.all_notes = game.note_module_hits;
  }
  mpt::StateHasher h;
  h.update_u64(0x4D50'3448'4153'4801ull);  // "MP4HASH", manifest version 1
  auto part = [&](const char* name, std::uint64_t d) {
    h.update_u64(d);
    if (items != nullptr) (*items)(name, 0, d);
  };
  {
    mpt::StateHasher p;
    hashManifestFields(game, p);
    part("fields", p.digest());
  }
  {
    mpt::StateHasher p;
    game.sdk->hashState(p);  // the SDK and the sound engine by value; module pointers by symbol
    part("sdk", p.digest());
  }
  {
    // The GX front end's game-visible state: a callback (by symbol) and a token, as canonical words.
    mpt::StateHasher p;
    CanonSink sink{&p, &c};
    const std::span<std::byte> gx = mpt::gx::game_visible_state();
    canonFields(&sink, gx.data(), gx.size());
    hashGxReadback(p);
    part("gx", p.digest());
  }
  // GWPlayerCfg, GWPlayer, GWSystem and GWGameStat are not hashed here as raw structs: they hold
  // bitfields, whose layout and padding the MSVC and Itanium ABIs may lay out differently. The symbol
  // pass covers them as globals; the deep hash still hashes them raw (#55 review).
  part("symbols", hashGameSymbols(c, items));
  part("memory", hashMemoryXplat(game, c, items));
  if (items != nullptr) {
    // Not part of the hash: how often each canonical rule fired, and the module words left raw. A
    // module_code_interior, module_raw or module_unknown hit is most likely an integer that falls in
    // the module range: each needs an explanation (ADR 0008, point 5).
    const std::pair<const char*, std::uint64_t> n[] = {
        {"count arena", counts.arena},           {"count module_symbol", counts.module_symbol},
        {"count module_text", counts.module_text}, {"count module_cxx", counts.module_cxx},
        {"count module_unknown", counts.module_unknown}, {"count nan32", counts.nan32},
        {"count nan64", counts.nan64}, {"count module_code_interior", counts.module_code_interior},
        {"count module_raw", counts.module_raw}, {"count module_misaligned", counts.module_misaligned}};
    for (const auto& [name, value] : n) (*items)(name, value, 0);
    for (const std::string& note : counts.notes) (*items)("note " + note, 0, 0);
  }
  return h.digest();
}

std::uint64_t stateHash(const MptMp4Game* game) {
  if (game == nullptr) return 0;
  return crossPlatformHash(*game, nullptr);
}

bool debugAllowed(const MptMp4Game* game) {
  return game != nullptr && game == g_game && game->debug_hooks && game->sdk != nullptr;
}

// Test only (ABI v1.3): the deep hash, on a game created with MPT_MP4_BOOT_DEBUG_HOOKS.
std::int32_t debugDeepHash(const MptMp4Game* game, std::uint64_t* out) {
  if (!debugAllowed(game) || out == nullptr) return MPT_MP4_ERR_ARGUMENT;
  *out = deepHash(*game);
  return MPT_MP4_OK;
}

// Test only (ABI v1.3): state_hash's parts and their digests.
std::int32_t debugHashItems(const MptMp4Game* game, MptMp4HashItemFn fn, void* user) {
  if (!debugAllowed(game) || fn == nullptr) return MPT_MP4_ERR_ARGUMENT;
  const Items items{fn, user};
  const std::uint64_t total = crossPlatformHash(*game, &items);
  items("state_hash", 0, total);
  return MPT_MP4_OK;
}

// Everything the deep hash digests as memory, in its order: the game data ranges, each RAM range
// (for a HuMem heap: its OSAlloc header and its allocated blocks' data, stacks excluded) and ARAM in
// use. For MPT_MP4_PERTURB_SAMPLE.
void collectSpans(void* user, const void* data, std::size_t size) {
  static_cast<std::vector<std::span<std::byte>>*>(user)->emplace_back(
      static_cast<std::byte*>(const_cast<void*>(data)), size);
}
void ignoreFields(void*, const void*, std::size_t) {}

std::vector<std::span<std::byte>> deepCoverage(const MptMp4Game& game, std::uint32_t cls) {
  std::vector<std::span<std::byte>> spans;
  auto add = [&](std::span<const std::byte> s) {
    if (!s.empty()) spans.emplace_back(const_cast<std::byte*>(s.data()), s.size());
  };
  if (cls == 0 || cls == 3)
    for (const std::span<std::byte>& r : gameStateRegions()) add(r);
  if (cls == 1 || cls == 3) {
    game.sdk->forEachHashedRamRange([&](const mpt::gc::Sdk::RamRange& r) {
      if (r.data != nullptr) {
        std::vector<std::span<std::byte>> blocks;
        if (mpt_mp4_hash_humem_heap(r.data, &ignoreFields, &collectSpans, &blocks) == 1) {
          add(r.bytes.first(r.bytes.size() - r.data_size));
          for (const auto& b : blocks) add(b);
          return;
        }
      }
      add(r.bytes);
    });
  }
  if (cls == 2 || cls == 3) {
    add(game.sdk->aramInUse());
    for (const ArmemBlock& b : armemBlocks(game)) add(b.bytes);
  }
  return spans;
}

// MPT_MP4_PERTURB_SAMPLE | (k << 8): a byte chosen from k alone, in class k % 4 (game data, RAM, ARAM,
// all), uniformly by byte.
std::byte* sampleByte(const MptMp4Game& game, std::uint32_t k) {
  const std::vector<std::span<std::byte>> spans = deepCoverage(game, k % 4);
  std::uint64_t total = 0;
  for (const auto& s : spans) total += s.size();
  if (total == 0) return nullptr;
  std::uint64_t at = splitmix(0x5A4D'504C'0000'0000ull ^ k) % total;
  for (const auto& s : spans) {
    if (at < s.size()) return s.data() + at;
    at -= s.size();
  }
  return nullptr;
}

// Test only (ABI v1.2): the byte debug_perturb flips for `target`, or nullptr.
std::byte* perturbByte(MptMp4Game& game, std::uint32_t target) {
  auto middle = [](std::span<const std::byte> s) -> std::byte* {
    return s.empty() ? nullptr : const_cast<std::byte*>(s.data() + s.size() / 2);
  };
  if ((target & 0xFF) == MPT_MP4_PERTURB_SAMPLE) return sampleByte(game, target >> 8);
  switch (target) {
    case MPT_MP4_PERTURB_GAME_DATA:
      return middle({reinterpret_cast<const std::byte*>(mpt_mp4_game_data_lo()),
                     static_cast<std::size_t>(mpt_mp4_game_data_hi() - mpt_mp4_game_data_lo())});
    case MPT_MP4_PERTURB_HEAP_BLOCK:
    case MPT_MP4_PERTURB_FREE_HEAP: {
      void* data = mpt_mp4_humem_find_block(target == MPT_MP4_PERTURB_HEAP_BLOCK, 64);
      return data != nullptr ? static_cast<std::byte*>(data) + 32 : nullptr;
    }
    case MPT_MP4_PERTURB_STACK:
      return static_cast<std::byte*>(mpt_mp4_humem_find_stack());
    case MPT_MP4_PERTURB_ARAM:
      return middle(game.sdk->aramInUse());
    case MPT_MP4_PERTURB_ARMEM: {
      const std::vector<ArmemBlock> blocks = armemBlocks(game);
      return blocks.empty() ? nullptr : middle(blocks.front().bytes);
    }
    case MPT_MP4_PERTURB_FREE_ARAM: {  // ARAM's last byte, unless a block holds it
      const std::span<std::byte> aram = game.sdk->aram();
      const std::vector<ArmemBlock> blocks = armemBlocks(game);
      if (aram.empty() || game.sdk->aramInUse().size() >= aram.size()) return nullptr;
      if (!blocks.empty() && blocks.back().bytes.data() + blocks.back().bytes.size() == aram.data() + aram.size())
        return nullptr;
      return aram.data() + aram.size() - 1;
    }
    case MPT_MP4_PERTURB_GX_READBACK:  // the viewport width's low mantissa byte: never makes a NaN
      return mpt::gx::gx_readback().data() + 36;
    case MPT_MP4_PERTURB_GLOBAL: {
      std::size_t size = 0;
      return static_cast<std::byte*>(mpt_mp4_registered_global(&size));
    }
    default:
      return nullptr;
  }
}

std::int32_t debugPerturb(MptMp4Game* game, std::uint32_t target) {
  const std::uint32_t cls = target & 0xFF;
  const bool sample = cls == MPT_MP4_PERTURB_SAMPLE;
  if (!debugAllowed(game) || (!sample && (target < MPT_MP4_PERTURB_GAME_DATA || target > MPT_MP4_PERTURB_GX_READBACK)))
    return MPT_MP4_ERR_ARGUMENT;
  // A flip of a sampled byte can change the walk that chose it (a heap header), so the second call
  // restores the remembered byte instead of choosing again.
  if (game->perturb_pending_target == target && game->perturb_pending != nullptr) {
    *game->perturb_pending ^= std::byte{0xFF};
    game->perturb_pending = nullptr;
    return MPT_MP4_OK;
  }
  std::byte* b = perturbByte(*game, target);
  if (b == nullptr) return MPT_MP4_ERR_STATE;
  *b ^= std::byte{0xFF};
  game->perturb_pending_target = target;
  game->perturb_pending = b;
  return MPT_MP4_OK;
}

void putU32(std::vector<std::byte>& v, std::uint32_t x) {
  for (int i = 0; i < 4; ++i) v.push_back(static_cast<std::byte>((x >> (8 * i)) & 0xFF));
}
void putU64(std::vector<std::byte>& v, std::uint64_t x) {
  putU32(v, static_cast<std::uint32_t>(x));
  putU32(v, static_cast<std::uint32_t>(x >> 32));
}
void putString(std::vector<std::byte>& v, const std::string& s) {
  putU32(v, static_cast<std::uint32_t>(s.size()));
  for (char c : s) v.push_back(static_cast<std::byte>(c));
}

struct Reader {
  const std::uint8_t* p;
  std::size_t left;
  bool ok = true;
  std::uint32_t u32() {
    if (left < 4) return ok = false, 0;
    const std::uint32_t x = std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
                            (std::uint32_t{p[3]} << 24);
    p += 4;
    left -= 4;
    return x;
  }
  std::uint8_t u8() {
    if (left < 1) return ok = false, 0;
    --left;
    return *p++;
  }
  std::uint64_t u64() {
    const std::uint64_t lo = u32();
    return lo | (std::uint64_t{u32()} << 32);
  }
  std::string str() {
    const std::uint32_t n = u32();
    if (!ok || left < n) return ok = false, std::string();
    std::string s(reinterpret_cast<const char*>(p), n);
    p += n;
    left -= n;
    return s;
  }
};

// [SDK state: arena and registered regions, including the card and its generation]
// [trailer] [trailer size: u32] [format: u32] [magic: u32]
// ADR 0014 rule 2: the game's own coroutine stacks (HuPrc processes, libco.c) for the SDK's scrub of
// the written copy. A running process's context is the SDK thread's (the SDK has it); the calling
// context's saved pointer is then live in the SDK thread's own stack.
mpt::gc::Sdk::TitleStacks titleStacks() {
  mpt::gc::Sdk::TitleStacks title;
  mpt_mp4_coroutine_stacks(
      [](void* user, void* lo, std::size_t size, void* sp) {
        auto& t = *static_cast<mpt::gc::Sdk::TitleStacks*>(user);
        t.stacks.push_back({static_cast<std::byte*>(lo), static_cast<std::byte*>(lo) + size});
        if (sp != nullptr) t.saved_sps.push_back(sp);
      },
      &title);
  if (void* caller = mpt_co_caller_saved_sp(); caller != nullptr) title.saved_sps.push_back(caller);
  return title;
}

std::vector<std::byte> buildState(const MptMp4Game& game) {
  const mpt::gc::Sdk::TitleStacks title = titleStacks();
  std::vector<std::byte> state = game.sdk->saveState(title);
  if (state.empty()) return state;  // called from inside a frame step (a report sink): refused
  // What the scrub did, through the report sink (OSReport's path), for the dump lane to check (ADR 0014
  // rule 2). A stack it could not resolve is reported, never a reason to fail the save.
  if (game.report != nullptr) {
    const mpt::gc::Sdk::ScrubReport& r = game.sdk->lastScrub();
    std::size_t processes = 0, with_record = 0;
    mpt_mp4_process_count(&processes, &with_record);
    char line[256];
    std::snprintf(line, sizeof line,
                  "mp4: save state scrub: stacks %zu whole %zu fresh %zu home %zu unresolved %zu bytes %llu, "
                  "stray %llu, title stacks %zu, processes %zu with records %zu\n",
                  r.stacks, r.whole, r.fresh, r.home_areas, r.unresolved, static_cast<unsigned long long>(r.bytes),
                  static_cast<unsigned long long>(r.stray), title.stacks.size(), processes, with_record);
    game.report(game.report_user, line);
  }
  const std::size_t start = state.size();
  putString(state, MPT_MP4_BUILD_ID);
  // The arena layout (PR #44): a state only loads into the same layout.
  putU64(state, game.sdk->mainRam().size());
  putU64(state, game.sdk->aram().size());
  putU64(state, game.sdk->arenaSize());
  putU32(state, game.gameplay_flags);
  putU64(state, game.frame_base);
  putU64(state, game.generation_base);
  putU32(state, game.resets);
  putU32(state, static_cast<std::uint32_t>(game.status));
  {
    const std::size_t n = std::min(game.fault.size(), kFaultBytes - 1);
    putU32(state, static_cast<std::uint32_t>(n));
    for (std::size_t i = 0; i < kFaultBytes; ++i)
      state.push_back(static_cast<std::byte>(i < n ? static_cast<unsigned char>(game.fault[i]) : 0));
  }
  const mpt::gx::ObjectIdCounters ids = mpt::gx::object_id_counters();
  putU32(state, ids.next_tex_obj_id);
  putU32(state, ids.next_tlut_obj_id);
  // Format 4: the 52 GX readback bytes, raw and in host byte order. That is fine for a save state,
  // which only loads into the build it came from (build ID check); the hash path (hashGxReadback)
  // serialises them as typed little-endian values instead.
  for (std::byte b : mpt::gx::gx_readback()) state.push_back(b);
  putU32(state, static_cast<std::uint32_t>(state.size() - start));
  putU32(state, kStateFormat);
  putU32(state, kStateMagic);
  return state;
}

MptMp4Status saveState(const MptMp4Game* game, std::uint8_t* buffer, std::size_t capacity, std::size_t* size) {
  if (game == nullptr || size == nullptr) return MPT_MP4_ERR_ARGUMENT;
  const std::vector<std::byte> state = buildState(*game);
  *size = state.size();
  if (state.empty()) return MPT_MP4_ERR_STATE;
  if (buffer == nullptr) return MPT_MP4_OK;
  if (capacity < state.size()) return MPT_MP4_ERR_BUFFER;
  std::memcpy(buffer, state.data(), state.size());
  return MPT_MP4_OK;
}

// A module state's trailer, read and checked (ADR 0014 rule 4). parseState makes every check a load
// makes, the SDK's included, and writes nothing: check_state is parseState alone, and load_state
// writes only once it has passed.
struct ParsedState {
  std::size_t sdk_size = 0;
  std::uint32_t flags = 0;
  std::uint64_t frame_base = 0;
  std::uint64_t generation_base = 0;
  std::uint32_t resets = 0;
  std::uint32_t status = 0;
  std::string fault_text;
  std::uint32_t tex_ids = 0;
  std::uint32_t tlut_ids = 0;
  std::array<std::byte, mpt::gx::kGxReadbackSize> gx_readback{};
  std::uint64_t frame = 0;  // frame_base + the SDK frame in the body: what frame() returns after the load
};

MptMp4Status parseState(const MptMp4Game* game, const std::uint8_t* data, std::size_t size, ParsedState& out,
                        MptMp4Error* error) {
  if (game == nullptr || data == nullptr || size < 12) {
    setError(error, "load_state: no state");
    return MPT_MP4_ERR_ARGUMENT;
  }
  Reader end{data + size - 12, 12};
  const std::uint32_t trailer = end.u32();
  const std::uint32_t format = end.u32();
  const std::uint32_t magic = end.u32();
  if (magic != kStateMagic || format != kStateFormat || trailer > size - 12) {
    setError(error, "load_state: not an MP4 module state of this layout version");
    return MPT_MP4_ERR_STATE;
  }
  out.sdk_size = size - 12 - trailer;
  Reader r{data + out.sdk_size, trailer};
  const std::string build = r.str();
  const std::uint64_t main_ram = r.u64();
  const std::uint64_t aram = r.u64();
  const std::uint64_t arena = r.u64();
  out.flags = r.u32();
  out.frame_base = r.u64();
  out.generation_base = r.u64();
  out.resets = r.u32();
  out.status = r.u32();
  {
    const std::uint32_t n = r.u32();
    for (std::size_t i = 0; i < kFaultBytes; ++i) {
      const char c = static_cast<char>(r.u8());
      if (i < n) out.fault_text.push_back(c);
    }
    if (n >= kFaultBytes) r.ok = false;
  }
  out.tex_ids = r.u32();
  out.tlut_ids = r.u32();
  for (std::byte& b : out.gx_readback) b = static_cast<std::byte>(r.u8());
  if (!r.ok || r.left != 0 || out.status > static_cast<std::uint32_t>(Status::faulted)) {
    setError(error, "load_state: damaged trailer");
    return MPT_MP4_ERR_STATE;
  }
  if (build != MPT_MP4_BUILD_ID) {
    setError(error, "load_state: the state is from build " + build + ", this module is " MPT_MP4_BUILD_ID);
    return MPT_MP4_ERR_STATE;
  }
  if (main_ram != game->sdk->mainRam().size() || aram != game->sdk->aram().size() ||
      arena != game->sdk->arenaSize()) {
    setError(error, "load_state: the state's arena layout (main RAM, ARAM, stacks) differs from this module's");
    return MPT_MP4_ERR_STATE;
  }
  std::uint64_t sdk_frame = 0;
  if (mpt::Result result = game->sdk->checkState({reinterpret_cast<const std::byte*>(data), out.sdk_size}, &sdk_frame);
      !result) {
    setError(error, "load_state: " + result.error());
    return MPT_MP4_ERR_STATE;
  }
  if (!mpt::mp4::state_frame(out.frame_base, sdk_frame, out.frame)) {
    setError(error, "load_state: the state's frame number is out of range");
    return MPT_MP4_ERR_STATE;
  }
  return MPT_MP4_OK;
}

MptMp4Status checkState(const MptMp4Game* game, const std::uint8_t* data, std::size_t size, std::uint64_t* frame,
                        MptMp4Error* error) {
  ParsedState parsed;
  const MptMp4Status s = parseState(game, data, size, parsed, error);
  if (s == MPT_MP4_OK && frame != nullptr) *frame = parsed.frame;
  return s;
}

MptMp4Status loadState(MptMp4Game* game, const std::uint8_t* data, std::size_t size, MptMp4Error* error) {
  ParsedState p;
  if (const MptMp4Status s = parseState(game, data, size, p, error); s != MPT_MP4_OK) return s;
  // Nothing has been written yet. Sdk::loadState repeats Sdk::checkState, which has just passed on
  // these same bytes, so a refusal from here on cannot happen: if it does, the module is wrong, and
  // the game halts as faulted rather than reporting a refusal that looks harmless.
  if (mpt::Result result = game->sdk->loadState({reinterpret_cast<const std::byte*>(data), p.sdk_size}); !result) {
    game->status = Status::faulted;
    game->fault = "load_state: the SDK refused a state it had accepted: " + result.error();
    setError(error, game->fault);
    return MPT_MP4_ERR_STATE;
  }
  game->gameplay_flags = p.flags;
  game->frame_base = p.frame_base;
  game->generation_base = p.generation_base;
  game->resets = p.resets;
  game->status = static_cast<Status>(p.status);
  game->fault = std::move(p.fault_text);
  mpt::gx::set_object_id_counters({p.tex_ids, p.tlut_ids});
  // Host byte order, as buildState wrote them (a state only loads into its own build).
  std::ranges::copy(p.gx_readback, mpt::gx::gx_readback().begin());
  game->renderer->reset_for_load_state();
  if (game->copy_trap) mpt::mp4::copy_trap_forget();
  game->image = mpt::gx::FrameImage{};
  game->audio.clear();
  game->perturb_pending = nullptr;
  return MPT_MP4_OK;
}

std::uint32_t stateFormat() { return kStateFormat; }

std::uint64_t saveMediaGeneration(const MptMp4Game* game) {
  return game ? game->generation_base + game->sdk->saveMediaGeneration() : 0;
}

MptMp4Status saveMedia(const MptMp4Game* game, std::uint8_t* buffer, std::size_t capacity, std::size_t* size,
                       std::uint32_t* format) {
  if (game == nullptr || size == nullptr) return MPT_MP4_ERR_ARGUMENT;
  const mpt::SaveMedia media = game->sdk->saveMedia();
  *size = media.data.size();
  if (format != nullptr) *format = media.format_version;
  if (buffer == nullptr) return MPT_MP4_OK;
  if (capacity < media.data.size()) return MPT_MP4_ERR_BUFFER;
  std::memcpy(buffer, media.data.data(), media.data.size());
  return MPT_MP4_OK;
}

std::uint32_t cardFormat() { return mpt::gc::Sdk::card_image_format_version(); }

void video(const MptMp4Game* game, MptMp4Video* out) {
  if (game == nullptr || out == nullptr || out->struct_size < MPT_MP4_VIDEO_SIZE_V1_0) return;
  const auto& img = game->image;
  const bool have = img.width != 0 && img.height != 0 && img.rgba.size() >= std::size_t{img.width} * img.height * 4;
  out->width = have ? img.width : 0;
  out->height = have ? img.height : 0;
  out->reserved = 0;
  out->pixels = have ? reinterpret_cast<const std::uint32_t*>(img.rgba.data()) : nullptr;
}

void audio(const MptMp4Game* game, MptMp4Audio* out) {
  if (game == nullptr || out == nullptr || out->struct_size < MPT_MP4_AUDIO_SIZE_V1_0) return;
  out->sample_rate = game->sdk->audioRate();
  out->channels = 2;
  out->reserved = 0;
  out->samples = game->audio.empty() ? nullptr : game->audio.data();
  out->frame_count = game->audio.size() / 2;
}

void rumble(const MptMp4Game* game, std::uint32_t out[4]) {
  if (game == nullptr || out == nullptr) return;
  const auto r = game->sdk->rumble();
  for (int i = 0; i < 4; ++i) out[i] = r[static_cast<std::size_t>(i)];
}

void setReport(MptMp4Game* game, MptMp4ReportFn fn, void* user) {
  if (game == nullptr) return;
  game->report = fn;
  game->report_user = user;
}

void party(const MptMp4Game* game, MptMp4Party* out) {
  if (game == nullptr || out == nullptr || out->struct_size < MPT_MP4_PARTY_SIZE_V1_0) return;
  mpt_mp4_read_party(out);
}

MptMp4StepResult statusOf(const MptMp4Game* game) { return game ? result(*game) : MPT_MP4_STEP_FAULTED; }

// ABI v1.4: arena use. OSAlloc's allocated blocks are the ranges forEachHashedRamRange reports with
// data (each block's header and data); the HuMem heaps are among them.
std::int32_t memoryUse(const MptMp4Game* game, MptMp4MemoryUse* out) {
  if (game == nullptr || out == nullptr || out->struct_size < MPT_MP4_MEMORY_USE_SIZE_V1_4) return MPT_MP4_ERR_ARGUMENT;
  // A caller built against the v1.4 struct passes 160 bytes: fill only what it has room for.
  const std::uint32_t size = std::min<std::uint32_t>(out->struct_size, sizeof(MptMp4MemoryUse));
  MptMp4MemoryUse use{};
  MptMp4MemoryUse* const caller = out;
  out = &use;
  out->struct_size = size;
  out->main_ram = game->sdk->mainRam().size();
  std::uint64_t used = 0;
  game->sdk->forEachHashedRamRange([&](const mpt::gc::Sdk::RamRange& r) {
    if (r.data != nullptr) used += r.bytes.size();
  });
  out->osalloc_used = used;
  const int heaps = std::min<int>(mpt_mp4_heap_count(), static_cast<int>(MPT_MP4_MEMORY_HEAPS));
  out->heap_count = static_cast<std::uint32_t>(heaps);
  for (int i = 0; i < heaps; ++i) {
    std::size_t heap_size = 0, heap_used = 0;
    mpt_mp4_heap_use(i, &heap_size, &heap_used);
    out->heap_size[i] = heap_size;
    out->heap_used[i] = heap_used;
  }
  out->aram_used = game->sdk->aramInUse().size();
  const mpt::gc::Sdk::IoCounts io = game->sdk->ioCounts();
  out->dvd_reads = io.dvd_reads;
  out->aram_transfers = io.aram_transfers;
  std::memcpy(caller, &use, size);
  return MPT_MP4_OK;
}

const MptMp4Api kApi = {
    sizeof(MptMp4Api), MPT_MP4_ABI_VERSION, MPT_MP4_BUILD_ID,
    &create, &destroy, &step, &frame, &fault, &frameRate, &stateHash, &saveState, &loadState, &stateFormat,
    &saveMediaGeneration, &saveMedia, &cardFormat, &video, &audio, &rumble, &setReport, &party, &statusOf,
    &debugPerturb, &debugDeepHash, &debugHashItems, &memoryUse, &checkState,
};

}  // namespace

extern "C" MPT_MP4_EXPORT const MptMp4Api* mpt_mp4_get_api(std::uint32_t abi_version) {
  if (abi_version != MPT_MP4_ABI_VERSION) return nullptr;
  // At load, before any create (module_loader.h asks for the table once per load).
  return takeLoadImage() ? &kApi : nullptr;
}
