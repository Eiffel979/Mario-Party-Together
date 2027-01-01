// The host side of Mp4Runtime::boot's guard check and Mp4Runtime::loadState (ADR 0014 rules 1 and 4),
// as functions of the module's API table, so tests can drive them with a fake table (no module, no
// dump: tests/mp4_loader/test_state_load.cpp).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>

#include "mpt/core/result.h"
#include "mpt/core/state.h"
#include "mpt/mp4/game_abi.h"
#include "mpt/mp4/stack_guard.h"
#include "mpt/mp4/state_header.h"

namespace mpt::mp4 {

// Rule 1: the loaded module's cookie (loaded_module_cookie) against the constant of its build ID.
inline Result check_module_cookie(const std::string& build_id, std::optional<std::uint64_t> cookie) {
  const std::uint64_t expected = stack_guard_constant(build_id);
  if (!cookie) return Result::failure("the game module has no stack guard cookie in its load config");
  if (*cookie != expected) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "the game module's stack guard is %016llx, build %s needs %016llx",
                  static_cast<unsigned long long>(*cookie), build_id.c_str(), static_cast<unsigned long long>(expected));
    return Result::failure(std::string(buf) + "; build the title again");
  }
  return Result::success();
}

// What this build expects of a state's header (state_header.h). `module_sha256`: the hash of the module
// file this process loaded (loaded_module_sha256).
inline StateExpectation expectation_of(const MptMp4Api* api, const Sha256Digest& module_sha256) {
  StateExpectation want;
  want.build_id = api->build_id != nullptr ? api->build_id : "";
  want.format = api->state_format();
  want.guard = stack_guard_constant(want.build_id);
  want.module_sha256 = module_sha256;
  return want;
}

inline std::string error_text(const MptMp4Error& e) { return std::string(e.message, strnlen(e.message, sizeof e.message)); }

inline MptMp4Error fresh_error() {
  MptMp4Error e{};
  e.struct_size = sizeof e;
  return e;
}

// Rule 4's load. Every check that can refuse runs before load_state writes a byte: the header
// (fingerprint, format, guard, raw size, SHA-256), the header against SaveState, then the module's
// check_state (its trailer and the SDK's checks), whose frame (trailer frame_base + the SDK frame
// in the body) must be the header's. After a successful load_state the game must be at that frame;
// if not, the module broke its own contract and the caller faults the runtime (`faulted`).
inline Result load_state_checked(const MptMp4Api* api, MptMp4Game* game, const Sha256Digest& module_sha256,
                                 const SaveState& state, bool* faulted = nullptr) {
  if (faulted != nullptr) *faulted = false;
  std::span<const std::byte> body;
  StateHeader h;
  if (Result r = check_state_header(state.data, expectation_of(api, module_sha256), body, &h); !r) return r;
  if (state.format_version != h.format || state.frame != h.frame)
    return Result::failure("the state's format or frame does not match its header");
  if (api->struct_size < MPT_MP4_API_SIZE_V1_5 || api->check_state == nullptr)
    return Result::failure("the game module cannot check a state before loading it (needs ABI v1.5)");
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(body.data());
  MptMp4Error e = fresh_error();
  std::uint64_t body_frame = 0;
  if (api->check_state(game, bytes, body.size(), &body_frame, &e) != MPT_MP4_OK) return Result::failure(error_text(e));
  if (body_frame != h.frame) {
    char buf[128];
    std::snprintf(buf, sizeof buf, "the state's data is at frame %llu, its header says %llu",
                  static_cast<unsigned long long>(body_frame), static_cast<unsigned long long>(h.frame));
    return Result::failure(buf);
  }
  e = fresh_error();
  // check_state accepted these bytes, so neither failure can happen in a correct module; the game may
  // already be overwritten, so each is a fault, not a refusal.
  if (api->load_state(game, bytes, body.size(), &e) != MPT_MP4_OK) {
    if (faulted != nullptr) *faulted = true;
    return Result::failure("the game module failed a state load it had checked: " + error_text(e));
  }
  if (const std::uint64_t at = api->frame(game); at != h.frame) {
    if (faulted != nullptr) *faulted = true;
    char buf[160];
    std::snprintf(buf, sizeof buf,
                  "the game module failed a state load it had checked: the game is at frame %llu, the state at %llu",
                  static_cast<unsigned long long>(at), static_cast<unsigned long long>(h.frame));
    return Result::failure(buf);
  }
  return Result::success();
}

}  // namespace mpt::mp4
