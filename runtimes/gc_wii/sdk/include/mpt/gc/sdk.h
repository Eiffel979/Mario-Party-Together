// Host-side control of the GameCube/Wii SDK replacement layer (ADR 0007, 0008).
//
// A title runtime (for example Mp4Runtime, P1-16) creates one Sdk, gives it the
// game's main() as the root coroutine, and calls stepFrame() once per VI field.
// All game-visible state lives in one arena; saveState() is that arena, and
// stateHash() hashes the SDK's part of the hash manifest by value.
//
// Uses core contract v1 types: InputFrame/PadState (input.h), SaveMedia
// (save_media.h), FrameRate (title_runtime.h), DeterministicRng, StateHasher and
// Result. All header-only: the SDK links nothing from core/.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/core/result.h"
#include "mpt/core/save_media.h"
#include "mpt/core/state.h"
#include "mpt/core/title_runtime.h"
#include "mpt/gc/audio.h"
#include "mpt/gc/file_source.h"

namespace mpt::gc {

enum class VideoStandard : std::uint8_t {
  ntsc,   // 60000/1001 Hz fields
  pal50,  // 50 Hz fields
};

struct CardConfig {
  bool inserted = true;  // slot A; slot B is always empty
  // Initial image (RuntimeConfig::save_media; our format, SaveMedia::format_version
  // == card_image_format_version()). nullopt = a blank, freshly formatted card with
  // the stable serial (ADR 0004 rules 3, 7).
  std::optional<SaveMedia> image;
  std::uint16_t size_mbits = 16;  // 4 (59 blocks), 8, 16 (251 blocks); blank cards only
  std::array<char, 4> game_code{{'G', 'A', 'M', 'E'}};  // the disc ID's game code
  std::array<char, 2> maker_code{{'0', '1'}};
};

struct SdkConfig {
  std::uint64_t seed = 0;  // RuntimeConfig::seed; derives the virtual clock's epoch
  VideoStandard video = VideoStandard::ntsc;
  const IFileSource* files = nullptr;  // the extracted disc; nullptr = an empty disc
  CardConfig card;
  // Run DVD/ARAM/CARD completion callbacks before the call returns, instead of
  // at the next SDK call boundary. A per-title choice (ADR 0008 §3 allows both).
  bool io_callbacks_before_return = false;
  std::uint32_t thread_stack_bytes = 256 * 1024;  // per SDK thread / coroutine
  // Emulated main RAM, where OSAlloc's arena lives. 24 MiB is the console's. A 64-bit port whose game
  // heaps grew (MP4: Party Board's TARGET_PC heaps are 4x the console's) sets a larger per-title
  // constant; it is part of the build fingerprint like every other SdkConfig constant. At most 1 GiB,
  // a multiple of 64 KiB.
  std::uint32_t main_ram_bytes = 24u << 20;
  // When set, an OSAllocFromHeap that cannot be satisfied faults the runtime (ADR 0011) instead of
  // returning NULL to the game. A per-title constant (ADR 0008 amendment, PR #44).
  bool fault_on_alloc_failure = false;
  // Arena placement. 0 = anywhere. Fixed bases for fresh-process save states
  // are P1-16 (ADR 0008 §11); create() fails if this address is unavailable.
  std::uintptr_t arena_base = 0;

  // The title's sound engine, stepped in pull mode on virtual AI ticks (see
  // mpt/gc/audio.h and mpt_gc/ai.h). Not attached = the game drives AI DMA itself.
  AudioEngine audio_engine;
  // false = null audio: DMA'd PCM is dropped, everything game-visible still runs.
  bool audio_output = true;
  // Registered globals: memory outside the arena that holds game-visible state
  // (a sound engine's or the game module's static data). Saved and restored
  // with the arena, never hashed raw; their owner hashes them by value. The
  // same regions must be passed for loadState (ADR 0008 §10).
  std::vector<std::span<std::byte>> state_regions;
  // Stable IDs for pointers outside the arena (ADR 0008 section 8 and its P1-13 amendment, point 5):
  // the title's registration table, e.g. MP4's module symbol table. Returns a non-zero ID for a
  // pointer it knows (a function or a module data symbol, by name and offset) and 0 otherwise. The
  // SDK's manifest and every engine hashing through hashGamePointer/hashGameFunction use it; unset or
  // 0, they keep the presence sentinels. A plain function, so no host pointer is kept for it.
  std::uint64_t (*pointer_id)(const void* p) = nullptr;
  // ARAM ranges that no DMA may touch, in either direction (ARStartDMA and ARQPostRequest, main RAM to
  // ARAM and ARAM to main RAM). A transfer whose ARAM range [addr, addr + length) overlaps one faults
  // the runtime with "<label>: ...". A per-title constant: a title guards ARAM it leaves out of its
  // state hash because nothing on PC uses it, so any traffic there is a port bug (MP4: msm's region,
  // ADR 0008, "Gate status after the writer fixes", point 3). Empty ranges are refused by create().
  // Two SDK writes to ARAM do not pass the guard: ARAlloc's memset of the block it returns and
  // mpt_gc_ARClear (a title allocator's own blocks, MP4's HuARMalloc above its floor). Both write zeros
  // only and move no bytes between main RAM and ARAM, so a guarded range they reach still holds the
  // zeros it held at boot, which is what leaving it out of the hash relies on. The guard is on DMA
  // because DMA is the only way a game's bytes get into or out of ARAM. (MP4 calls ARAlloc nowhere:
  // msmSysInit takes its skipARInit path, audio.c.)
  struct AramGuard {
    std::uint32_t begin = 0;  // inclusive
    std::uint32_t end = 0;    // exclusive
    std::string label;
  };
  std::vector<AramGuard> aram_guards;
};

enum class StepStatus : std::uint8_t {
  running,          // the frame ran; call stepFrame again
  halted,           // the root coroutine returned (main() ended)
  reset_requested,  // the game called OSResetSystem
  faulted,          // a fatal SDK error or OSPanic; see fault()
};

// Fixed SDK constants that are part of the determinism contract.
inline constexpr std::uint32_t kTimerClockHz = 40'500'000;    // bus clock / 4
inline constexpr std::uint32_t kTimeQueryQuantumTicks = 405;  // 10 µs per OSGetTime/OSGetTick (ADR 0008 §2)
inline constexpr std::int64_t kWatchdogTicks = 60ll * kTimerClockHz;  // a frame may not run 60 virtual s
inline constexpr std::uint64_t kStableCardSerial = 0x4D50'5447'4352'4431ull;  // "MPTGCRD1", ADR 0004 rule 7
inline constexpr std::uint32_t kMaxThreads = 32;  // SDK threads incl. the root; game processes use their own

// How the SDK's manifest hashes pointers, for engines and title manifests that
// hash their own state (ADR 0008 §8): a data pointer as its arena offset (null and
// out-of-arena as sentinels), a function pointer as a stable ID (a presence
// sentinel until P1-16's registration table). Need a live Sdk.
std::uint64_t hashGamePointer(const void* p);
std::uint64_t hashGameFunction(const void* f);

// ADR 0014 rule 3's switch check (src/switch_check.cpp): on in Debug builds and with
// MPT_GC_SWITCH_CHECK=ON, off otherwise. Process-wide; for tests and the dump lane.
void setSwitchCheck(bool on);
bool switchCheck();

class Sdk {
 public:
  using MainFn = void (*)(void* arg);

  // Only one Sdk may exist at a time: the C API (OS*, DVD*, ...) talks to it.
  static Result create(const SdkConfig& config, MainFn main, void* arg, std::unique_ptr<Sdk>& out);
  ~Sdk();
  Sdk(const Sdk&) = delete;
  Sdk& operator=(const Sdk&) = delete;

  // Runs one VI field. `input.frame` must equal frame(). Frame 0 runs main()
  // from boot to its first retrace wait; every later frame starts with the
  // retrace interrupt (pre-retrace callback, PAD latch, post-retrace callback).
  StepStatus stepFrame(const InputFrame& input);

  std::uint64_t frame() const;
  const std::string& fault() const;

  // The SDK's part of the hash manifest (ADR 0008 §8), by value.
  void hashState(StateHasher& hasher) const;
  std::uint64_t stateHash() const;

  // The save state: the whole arena (SDK state, main RAM, ARAM, card, stacks). Valid only for the
  // same build at the same arena and code addresses (ADR 0008 §10-11, ADR 0014: across processes of
  // one build and platform); loadState rejects anything else before it changes anything. Only between
  // frames: inside a frame step (a report sink, a host call) it returns an empty state.
  //
  // The written copy has its dead stack scrubbed (ADR 0014 rule 2); the live arena is never changed.
  // Every arena stack is filled with kStackScrubPaint below its saved stack pointer, and so is the
  // home area of the suspended context-switch call just above the saved frame (Win64). A context
  // nothing has entered yet is live only in its saved frame. The stacks of free and exited SDK threads
  // are scrubbed whole. A title that runs its own coroutines on arena stacks passes them in `title`.
  struct TitleStacks {
    struct Stack {
      std::byte* lo = nullptr;  // the stack's usable bytes: [lo, hi), records and canaries left out
      std::byte* hi = nullptr;
    };
    std::vector<Stack> stacks;
    // The saved stack pointers of the title's suspended coroutines, and of the SDK thread that runs
    // them while one of them is running (libco's caller context). Never a stale one: a running
    // coroutine's context is the SDK thread's, which the SDK knows.
    std::vector<const void*> saved_sps;
  };
  // What the last saveState scrubbed, for tests and the dump lane. A stack with no saved stack pointer
  // inside it, or with more than one, is left as it is and counted in `unresolved`.
  struct ScrubReport {
    std::size_t stacks = 0;      // stacks scrubbed below a saved stack pointer
    std::size_t whole = 0;       // free or exited SDK thread stacks, scrubbed whole
    std::size_t fresh = 0;       // of `stacks`, contexts nothing has entered yet
    std::size_t home_areas = 0;  // home areas scrubbed
    std::size_t unresolved = 0;
    std::uint64_t bytes = 0;     // bytes written with the paint
    // Non-zero bytes in the unused end of the card region, right below the root thread's stack. Always 0
    // unless a frame ran off that stack (issue #188); stepFrame faults on it too.
    std::uint64_t stray = 0;
  };
  static constexpr std::byte kStackScrubPaint{0xA5};  // libco's paint (runtimes/gc_wii/mp4/src/libco.c)
  std::vector<std::byte> saveState(const TitleStacks& title = {}) const;
  const ScrubReport& lastScrub() const;
  Result loadState(std::span<const std::byte> state);
  // Every check loadState makes, without writing anything (ADR 0014 rule 4): a refused state leaves
  // the running game as it was. On success `frame` (if not null) is the SDK frame the state holds.
  Result checkState(std::span<const std::byte> state, std::uint64_t* frame = nullptr) const;

  // Save media (ADR 0004). The generation counts committed card writes; both the
  // image and the generation are in the save state, so loadState restores them
  // (rule 9). Card writes complete inside the call (zero-frame latency, rule 4).
  std::uint64_t saveMediaGeneration() const;
  SaveMedia saveMedia() const;
  static std::uint32_t card_image_format_version();

  // The field rate (60000/1001 or 50/1), for ITitleRuntime::frameRate() (ADR 0003).
  FrameRate frameRate() const;

  // Host-visible outputs (presentation only, never game input).
  std::array<std::uint32_t, 4> rumble() const;  // PADControlMotor state per port
  void setReportSink(std::function<void(const char*)> sink);  // OSReport text
  // DMA'd audio since the last call: interleaved s16 stereo at audioRate() Hz.
  // Empty with null audio output. The shell resamples it to the device.
  std::vector<std::int16_t> takeAudio();
  std::uint32_t audioRate() const;
  // Stereo frames DMA'd so far. Game-side state: identical with null output.
  std::uint64_t audioFrames() const;

  // Virtual time without a time-query quantum, for the runtime and tests.
  std::int64_t now() const;
  std::int64_t epoch() const;

  // Arena regions, for tests and the runtime (hashing pointers as offsets).
  std::byte* arenaBase() const;
  std::size_t arenaSize() const;
  std::span<std::byte> mainRam() const;
  std::span<std::byte> aram() const;

  // The memory a title's state hash covers (P1-16): main RAM except free OSAlloc heap space, and
  // ARAM in use. Ranges are reported in address order: each allocated block of an active heap
  // (header and data; `data` is what OSAlloc returned) and every stretch of main RAM outside all
  // active heaps (`data` == nullptr). Free blocks never appear, so their bytes never reach a hash.
  struct RamRange {
    std::span<const std::byte> bytes;
    const std::byte* data = nullptr;  // allocated blocks only
    std::size_t data_size = 0;
  };
  void forEachHashedRamRange(const std::function<void(const RamRange&)>& fn) const;
  // ARAM below the ARAlloc top: the reserved base plus everything ARAlloc handed out.
  std::span<const std::byte> aramInUse() const;

  // DVD reads and ARAM transfers since boot (host-side counts, never saved or hashed): a frame in
  // which either grows is a load frame for frame-time measurements (ADR 0008, "Stale heap bytes").
  struct IoCounts {
    std::uint64_t dvd_reads = 0;
    std::uint64_t aram_transfers = 0;
  };
  IoCounts ioCounts() const;

  struct Impl;

 private:
  explicit Sdk(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace mpt::gc
