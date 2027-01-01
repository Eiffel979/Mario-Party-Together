// Save states across processes (ADR 0014 rules 1, 2, 4 and 10; the hooks P2-72 builds on).
//
//   --verify-replay R --state-save-at N[,N...] DIR [--state-refusals]
//       Plays replay R and checks every checkpoint as --verify-replay does. Before frame N it saves the
//       state to DIR/mp4-state-<N>.bin and prints its raw size, its zstd level 3 size, the /GS guard
//       words it carries (suspended guarded functions; stack_guard.h) and the state hash. With
//       --state-refusals it then damages copies of a state from an EARLIER frame (the previous save, or
//       for the first one an extra save at half its frame), one per check of rule 4, plus two the
//       module refuses (its trailer, a frame sum that wraps) and two whose header and body frames disagree
//       (qa's B1 cases),
//       loads each into the running game, and requires each to be refused with every live byte of the
//       game (its whole saveState) unchanged. A load that slipped through would show, since the body
//       is from another frame. The run then goes on and must still match every later checkpoint.
//       Each save also prints the module's scrub report (ADR 0014 rule 2) and fails the run if a stack
//       was unresolved, if anything was written below the stacks (issue #188), or if the title stacks
//       the scrub found are not the libco records counted by a plain scan of the written arena for
//       libco's magic (libco_records, independent of HuMem).
//   --verify-replay R --state-resume FILE
//       A fresh process: starts the session from R's header, loads FILE, and plays R's inputs from the
//       state's frame, comparing the state hash at every later checkpoint with R's trail (the run that
//       was never interrupted). The party digest is not compared: the Director's event log starts at
//       the load. Prints PASS only if every later checkpoint matches through the end of R.
//
// Test only: nothing here is in the shell. The files hold the user's game state and stay outside the
// repository and MPT_DUMP_DIR (path_guard.h).
#pragma once

#include <zstd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <optional>
#include <string>
#include <vector>

#include "../../runtimes/gc_wii/mp4/host/src/module_loader.h"
#include "mpt/core/replay.h"
#include "mpt/core/session.h"
#include "mpt/mp4/runtime.h"
#include "mpt/mp4/stack_guard.h"
#include "mpt/mp4/state_header.h"
#include "stack_guard.h"

namespace mpt::dump_lane::state_trip {

struct Options {
  std::vector<std::uint64_t> save_at;
  std::filesystem::path dir;
  bool refusals = false;
  std::filesystem::path resume;
  bool active() const { return !save_at.empty() || !resume.empty(); }
};

// File: "MPTSTATE" | u64 frame | u32 format | u32 0 | SaveState::data.
inline constexpr char kFileMagic[8] = {'M', 'P', 'T', 'S', 'T', 'A', 'T', 'E'};

inline bool write_state(const std::filesystem::path& path, const SaveState& s) {
  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  const std::uint32_t format = s.format_version, zero = 0;
  f.write(kFileMagic, 8);
  f.write(reinterpret_cast<const char*>(&s.frame), 8);
  f.write(reinterpret_cast<const char*>(&format), 4);
  f.write(reinterpret_cast<const char*>(&zero), 4);
  f.write(reinterpret_cast<const char*>(s.data.data()), static_cast<std::streamsize>(s.data.size()));
  f.close();
  return static_cast<bool>(f);
}

inline std::optional<SaveState> read_state(const std::vector<std::byte>& bytes) {
  if (bytes.size() < 24 || std::memcmp(bytes.data(), kFileMagic, 8) != 0) return std::nullopt;
  SaveState s;
  s.title = TitleId::mp4;
  std::memcpy(&s.frame, bytes.data() + 8, 8);
  std::memcpy(&s.format_version, bytes.data() + 16, 4);
  s.data.assign(bytes.begin() + 24, bytes.end());
  return s;
}

// The zstd level 3 size of `data` (ADR 0014 rule 10), or 0 on an error.
inline std::size_t zstd3_size(const std::vector<std::byte>& data) {
  std::vector<std::byte> out(ZSTD_compressBound(data.size()));
  const std::size_t n = ZSTD_compress(out.data(), out.size(), data.data(), data.size(), 3);
  return ZSTD_isError(n) ? 0 : n;
}

// The SDK save header right after the MP4 state header (runtimes/gc_wii/sdk/src/sdk.cpp SaveHeader):
// u64 magic, state_size, arena_size, arena_base, ... then SdkState, which is part of the arena.
inline std::size_t guard_words(const SaveState& s, std::uint64_t cookie) {
  const std::size_t at = mp4::kStateHeaderBytes;
  if (s.data.size() < at + 64) return 0;
  std::uint64_t arena_size = 0, arena_base = 0;
  std::memcpy(&arena_size, s.data.data() + at + 16, 8);
  std::memcpy(&arena_base, s.data.data() + at + 24, 8);
  if (s.data.size() < at + 64 + arena_size) return 0;
  return stack_guard::find_guards(s.data.data() + at + 64, static_cast<std::uintptr_t>(arena_base),
                                  static_cast<std::size_t>(arena_size), cookie)
      .size();
}

// One refusal: `damaged` must fail to load, with every live byte of the game as it was (`live`: the
// game's saveState from just before) and the runtime still running.
inline bool expect_refusal(Session& session, const char* what, const SaveState& damaged, const char* want,
                           const SaveState& live) {
  const std::uint64_t before = session.runtime().stateHash();
  const std::uint64_t frame = session.frame();
  const Result r = session.loadState(damaged);
  const bool refused = !r;
  const bool unchanged = session.runtime().stateHash() == before && session.frame() == frame &&
                         session.runtime().status().status == RuntimeStatus::running &&
                         session.runtime().saveState().data == live.data;
  const bool named = refused && r.error().find(want) != std::string::npos;
  std::printf("dump lane: state refusal %-14s %s, %s, game %s: %s\n", what, refused ? "refused" : "LOADED",
              named ? "the right check" : "WRONG CHECK", unchanged ? "unchanged (all live bytes)" : "CHANGED",
              refused ? r.error().c_str() : "-");
  return refused && named && unchanged;
}

inline SaveState with_header(const SaveState& s, const std::function<void(mp4::StateHeader&)>& change) {
  SaveState d = s;
  mp4::StateHeader h;
  (void)mp4::read_state_header(d.data, h);
  change(h);
  std::span<std::byte> all(d.data);
  mp4::write_state_header(all, h, std::span<const std::byte>(d.data).subspan(mp4::kStateHeaderBytes));
  return d;
}

// The offset in a state's data of the module trailer's frame_base (runtimes/gc_wii/mp4/src/abi.cpp
// buildState): the trailer ends with u32 size, u32 format, u32 magic, and starts with the build ID
// (u32 length + bytes), then u64 main RAM, ARAM and arena sizes and u32 gameplay flags.
inline std::optional<std::size_t> trailer_frame_base_at(const SaveState& s) {
  if (s.data.size() < mp4::kStateHeaderBytes + 12) return std::nullopt;
  std::uint32_t trailer = 0, id_len = 0;
  std::memcpy(&trailer, s.data.data() + s.data.size() - 12, 4);
  if (trailer + 12 > s.data.size() - mp4::kStateHeaderBytes) return std::nullopt;
  const std::size_t start = s.data.size() - 12 - trailer;
  std::memcpy(&id_len, s.data.data() + start, 4);
  const std::size_t at = start + 4 + id_len + 3 * 8 + 4;
  if (at + 8 > s.data.size() - 12) return std::nullopt;
  return at;
}

// Rule 4's refusals, on damaged copies of `s`, a state from an earlier frame than the game (`live`).
inline bool refusals(Session& session, const SaveState& s, const SaveState& live) {
  bool ok = true;
  ok &= expect_refusal(session, "fingerprint", with_header(s, [](mp4::StateHeader& h) { h.build_id = "mp4-ffffffffffffffff"; }),
                       "build fingerprint", live);
  // The same build ID, other module bytes (ADR 0015, amendment for #189, item 7).
  ok &= expect_refusal(session, "module hash", with_header(s, [](mp4::StateHeader& h) { h.module_sha256[0] ^= 1; }),
                       "other bytes", live);
  {
    SaveState d = with_header(s, [](mp4::StateHeader& h) { h.format = 5; });
    d.format_version = 5;
    ok &= expect_refusal(session, "format", d, "state format 5", live);
  }
  ok &= expect_refusal(session, "guard", with_header(s, [](mp4::StateHeader& h) { h.guard ^= 0x10; }), "stack guard",
                       live);
  {
    SaveState d = s;
    d.data.push_back(std::byte{0});
    ok &= expect_refusal(session, "raw size", d, "raw size", live);
  }
  {
    SaveState d = s;
    d.data[d.data.size() / 2] ^= std::byte{1};
    ok &= expect_refusal(session, "sha-256", d, "SHA-256", live);
  }
  {
    // Past the header's checks (a correct digest): the module's own trailer check refuses it.
    SaveState d = s;
    d.data[d.data.size() - 1] ^= std::byte{0x40};  // the trailer's magic
    d = with_header(d, [](mp4::StateHeader&) {});
    ok &= expect_refusal(session, "trailer", d, "not an MP4 module state", live);
  }
  {
    // qa's B1 case (a): the header frame and SaveState::frame both +5, the body and digest untouched.
    SaveState d = with_header(s, [](mp4::StateHeader& h) { h.frame += 5; });
    d.frame += 5;
    ok &= expect_refusal(session, "header frame", d, "the state's data is at frame", live);
  }
  {
    // qa's B1 case (b): the trailer's frame_base +5 and the SHA-256 recomputed.
    SaveState d = s;
    const std::optional<std::size_t> at = trailer_frame_base_at(d);
    if (!at) {
      std::puts("dump lane: state refusal body frame: cannot find the trailer's frame_base: FAIL");
      ok = false;
    } else {
      std::uint64_t base = 0;
      std::memcpy(&base, d.data.data() + *at, 8);
      base += 5;
      std::memcpy(d.data.data() + *at, &base, 8);
      d = with_header(d, [](mp4::StateHeader&) {});
      ok &= expect_refusal(session, "body frame", d, "the state's data is at frame", live);
      // #186: a frame_base so large that adding the SDK's frame wraps, the header moved along with it.
      base = ~std::uint64_t{0};
      std::memcpy(d.data.data() + *at, &base, 8);
      d = with_header(d, [](mp4::StateHeader& h) { h.frame -= 1; });
      d.frame -= 1;
      ok &= expect_refusal(session, "frame wraps", d, "frame number is out of range", live);
    }
  }
  return ok;
}

// A1: libco coroutine records in the written arena, found by their magic (runtimes/gc_wii/mp4/src/
// libco.c: MptCoThread {sp, entry, magic, usable}, magic "MPTLIBCO" at +16, cleared by co_delete).
// A plain scan of the bytes, sharing nothing with the scrub's HuMem walk.
inline std::size_t libco_records(const SaveState& s) {
  constexpr std::uint64_t kMagic = 0x4D50544C4942434Full;
  const std::size_t at = mp4::kStateHeaderBytes;
  if (s.data.size() < at + 64) return 0;
  std::uint64_t arena_size = 0;
  std::memcpy(&arena_size, s.data.data() + at + 16, 8);
  if (s.data.size() < at + 64 + arena_size) return 0;
  const std::byte* arena = s.data.data() + at + 64;
  std::size_t n = 0;
  for (std::size_t i = 0; i + 32 <= arena_size; i += 8) {
    std::uint64_t magic = 0, entry = 0, usable = 0;
    std::memcpy(&magic, arena + i + 16, 8);
    if (magic != kMagic) continue;
    std::memcpy(&entry, arena + i + 8, 8);
    std::memcpy(&usable, arena + i + 24, 8);
    if (entry != 0 && usable != 0 && usable < arena_size) ++n;
  }
  return n;
}

// The module's scrub report (abi.cpp buildState, through the report sink), one per saveState.
struct ScrubLine {
  bool seen = false;
  unsigned long long stacks = 0, whole = 0, fresh = 0, home = 0, unresolved = 0, bytes = 0, stray = 0;
  unsigned long long title_stacks = 0, processes = 0, with_records = 0;
};

inline void capture_scrub(void* user, const char* text) {
  constexpr const char* kPrefix = "mp4: save state scrub: ";
  if (std::strncmp(text, kPrefix, std::strlen(kPrefix)) != 0) return;
  auto* line = static_cast<ScrubLine*>(user);
  ScrubLine l;
  const auto field = [&](const char* label, unsigned long long& out) {
    const char* at = std::strstr(text, label);
    if (at == nullptr) return false;
    char* end = nullptr;
    out = std::strtoull(at + std::strlen(label), &end, 10);
    return end != at + std::strlen(label);
  };
  l.seen = field(" stacks ", l.stacks) && field(" whole ", l.whole) && field(" fresh ", l.fresh) &&
           field(" home ", l.home) && field(" unresolved ", l.unresolved) && field(" bytes ", l.bytes) &&
           field(" stray ", l.stray) &&
           field("title stacks ", l.title_stacks) && field("processes ", l.processes) &&
           field("with records ", l.with_records);
  *line = l;
}

// Rule 2 on the real game: every stack resolved, and every coroutine stack in the arena among those
// scrubbed. A stack the walk misses is not "unresolved", it is absent, so the title stacks are
// compared with the libco records a byte scan of the written state finds (libco_records), which
// shares no code with the walk. The module's own process count (processes, with records) shares the
// walk's HuMem code and is printed for reference. `stray` counts bytes written below the root thread's
// stack, where nothing belongs: a host library's frame that ran off it (issue #188).
inline bool check_scrub(const ScrubLine& l, std::size_t records) {
  const bool ok = l.seen && l.unresolved == 0 && l.stray == 0 && l.title_stacks == records;
  std::printf("dump lane: scrub: stacks %llu, whole %llu, fresh %llu, home areas %llu, unresolved %llu, painted %llu "
              "bytes, stray below the stacks %llu; title stacks %llu, libco records by scan %zu; HuPrc processes %llu "
              "(with records %llu): %s\n",
              l.stacks, l.whole, l.fresh, l.home, l.unresolved, l.bytes, l.stray, l.title_stacks, records, l.processes,
              l.with_records, !l.seen ? "NO REPORT" : ok ? "ok" : "FAIL");
  return ok;
}

inline bool checkpoint_due(const Replay& replay, std::uint64_t frame) {
  return replay.header.checkpoint_interval != 0 && frame % replay.header.checkpoint_interval == 0;
}

// --state-save-at: verify the replay, saving at the given frames. 0 on PASS.
inline int save_run(Session& session, const Replay& replay, const Options& o) {
  const std::optional<std::uint64_t> cookie = mp4::loaded_module_cookie();
  auto* mp4 = dynamic_cast<mp4::Mp4Runtime*>(&session.runtime());
  ScrubLine scrub;
  if (mp4 != nullptr) mp4->setReportSink(&capture_scrub, &scrub);
  ReplayReader reader(replay);
  InputFrame in;
  std::size_t next = 0, matched = 0;
  bool ok = true;
  // The refusals damage a state from an earlier frame than the game's: the previous save, or for the
  // first save one taken at half its frame (in memory only).
  std::optional<SaveState> earlier;
  std::uint64_t first_at = 0;
  for (std::uint64_t at : o.save_at)
    if (first_at == 0 || at < first_at) first_at = at;
  const std::uint64_t early_at = first_at / 2;
  while (reader.next(in)) {
    if (o.refusals && first_at != 0 && session.frame() == early_at && !earlier) earlier = session.runtime().saveState();
    for (std::uint64_t at : o.save_at) {
      if (at != session.frame()) continue;
      scrub = ScrubLine{};
      const SaveState s = session.runtime().saveState();
      ok &= check_scrub(scrub, libco_records(s));
      const std::filesystem::path path = o.dir / ("mp4-state-" + std::to_string(at) + ".bin");
      const bool written = !s.data.empty() && write_state(path, s);
      std::printf("dump lane: state at frame %llu: raw %zu bytes, zstd -3 %zu bytes, %zu guard words, hash %016llx, %s\n",
                  static_cast<unsigned long long>(at), s.data.size(), zstd3_size(s.data),
                  cookie ? guard_words(s, *cookie) : std::size_t{0},
                  static_cast<unsigned long long>(session.runtime().stateHash()), written ? "written" : "NOT WRITTEN");
      ok &= written;
      if (o.refusals) {
        if (earlier && earlier->frame < s.frame) {
          std::printf("dump lane: state refusals on a body from frame %llu, the game at frame %llu\n",
                      static_cast<unsigned long long>(earlier->frame), static_cast<unsigned long long>(s.frame));
          ok &= refusals(session, *earlier, s);
        } else {
          std::puts("dump lane: state refusals: no state from an earlier frame: FAIL");
          ok = false;
        }
        earlier = s;
      }
    }
    if (Result r = session.step(in); !r) {
      std::printf("dump lane: step failed at frame %llu: %s\n", static_cast<unsigned long long>(in.frame), r.error().c_str());
      return 1;
    }
    if (!checkpoint_due(replay, session.frame())) continue;
    if (next < replay.checkpoints.size() && replay.checkpoints[next].frame == session.frame()) {
      const std::uint64_t got = session.runtime().stateHash();
      if (got != replay.checkpoints[next].state_hash) {
        std::printf("dump lane: state hash differs at frame %llu\n", static_cast<unsigned long long>(session.frame()));
        return 1;
      }
      ++matched;
      ++next;
    }
  }
  std::printf("dump lane: state-save run matched %zu of %zu checkpoints: %s\n", matched, replay.checkpoints.size(),
              ok && matched == replay.checkpoints.size() ? "PASS" : "FAIL");
  return ok && matched == replay.checkpoints.size() ? 0 : 1;
}

// --state-resume: load in this (fresh) process and go on. 0 on PASS.
inline int resume_run(Session& session, const Replay& replay, const std::vector<std::byte>& bytes) {
  const std::optional<SaveState> s = read_state(bytes);
  if (!s) {
    std::puts("dump lane: not a --state-save-at file");
    return 1;
  }
  if (Result r = session.loadState(*s); !r) {
    std::printf("dump lane: state resume: load refused: %s\n", r.error().c_str());
    return 1;
  }
  std::printf("dump lane: state resume: loaded frame %llu, hash %016llx\n", static_cast<unsigned long long>(s->frame),
              static_cast<unsigned long long>(session.runtime().stateHash()));
  ReplayReader reader(replay);
  InputFrame in;
  std::size_t next = 0;
  while (next < replay.checkpoints.size() && replay.checkpoints[next].frame <= s->frame) ++next;
  const std::size_t first = next;
  std::size_t matched = 0;
  while (reader.next(in)) {
    if (in.frame < s->frame) continue;
    if (Result r = session.step(in); !r) {
      std::printf("dump lane: step failed at frame %llu: %s\n", static_cast<unsigned long long>(in.frame), r.error().c_str());
      return 1;
    }
    if (!checkpoint_due(replay, session.frame())) continue;
    if (next < replay.checkpoints.size() && replay.checkpoints[next].frame == session.frame()) {
      const std::uint64_t got = session.runtime().stateHash();
      if (got != replay.checkpoints[next].state_hash) {
        std::printf("dump lane: state resume: hash %016llx differs from the uninterrupted run's %016llx at frame %llu\n",
                    static_cast<unsigned long long>(got), static_cast<unsigned long long>(replay.checkpoints[next].state_hash),
                    static_cast<unsigned long long>(session.frame()));
        return 1;
      }
      ++matched;
      ++next;
    }
  }
  const bool all = next == replay.checkpoints.size();
  std::printf("dump lane: state resume from frame %llu matched %zu checkpoints (%zu to go after the load), last hash "
              "%016llx: %s\n",
              static_cast<unsigned long long>(s->frame), matched, replay.checkpoints.size() - first,
              static_cast<unsigned long long>(session.runtime().stateHash()), all ? "PASS" : "FAIL");
  return all ? 0 : 1;
}

}  // namespace mpt::dump_lane::state_trip
