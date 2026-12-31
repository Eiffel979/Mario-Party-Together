// A stub MP4 game module for the host loader test (test_module_loader.cpp): no game code, no SDK and
// no dump, only the module's one export. It is linked exactly like the real module, at the fixed
// image base, through mpt_mp4_fixed_base_link (runtimes/gc_wii/mp4/layout.cmake), so public CI checks
// the fixed base on Windows (/BASE /DYNAMICBASE:NO /FIXED) and on Linux (lld --image-base, glibc's
// loader) without Party Board.
//
// Variants, by compile definition:
//   MPT_STUB_API_SIZE   the table's struct_size: MPT_MP4_API_SIZE_V1_1 (status set) or _V1_0 (no status)
//   MPT_STUB_NO_EXPORT  export no mpt_mp4_get_api at all
//   MPT_STUB_BIG_IMAGE  a 256 KiB zero-filled global, so an image linked 64 KiB below a 4 GiB boundary
//                       crosses it
//   MPT_STUB_FIXED_COOKIE  build ID MPT_STUB_COOKIE_ID and the fixed /GS cookie of that ID, defined as the
//                       game module defines it (runtimes/gc_wii/mp4/src/security_cookie.cpp, ADR 0014 rule 1)
//   MPT_STUB_GAME       a v1.5 table with a synthetic game behind it, for Mp4Runtime (test_runtime.cpp)
#include "mpt/mp4/game_abi.h"

#ifdef MPT_STUB_GAME
#include <cstdio>
#include <cstring>
#endif

#if defined(MPT_STUB_FIXED_COOKIE) && defined(_WIN32)
#include <cstdint>

#include "mpt/mp4/stack_guard.h"
extern "C" {
constinit std::uintptr_t __security_cookie = mpt::mp4::stack_guard_constant(MPT_STUB_COOKIE_ID);
constinit std::uintptr_t __security_cookie_complement = ~mpt::mp4::stack_guard_constant(MPT_STUB_COOKIE_ID);
}
#endif

#ifndef MPT_STUB_NO_EXPORT

namespace {

MptMp4StepResult stubStatus(const MptMp4Game*) { return MPT_MP4_STEP_RUNNING; }

MptMp4Api g_api = {};  // module data: its address shows where the module was mapped

#ifdef MPT_STUB_BIG_IMAGE
volatile unsigned char g_big[256 * 1024];  // zero-filled: part of the image size, not of the file
#endif

#ifdef MPT_STUB_GAME
// The game: a frame count and one "trap" byte. A state is [u64 frame][u8 trap][zeros], 64 bytes. The trap
// makes load_state break the promise check_state made, as only a wrong module could:
//   1  the load succeeds, but the game ends one frame late
//   2  the load reports an error after it has written
// In both cases the module itself still says "running": only the host can know.
constexpr size_t kStubState = 64;
struct StubGame {
  uint64_t frame;
  uint8_t trap;
};
StubGame g_game;
bool g_alive = false;
StubGame* stub(MptMp4Game* g) { return reinterpret_cast<StubGame*>(g); }
const StubGame* stub(const MptMp4Game* g) { return reinterpret_cast<const StubGame*>(g); }

MptMp4Status stubCreate(const MptMp4BootConfig*, MptMp4Game** out, MptMp4Error* e) {
  if (g_alive) {
    std::snprintf(e->message, sizeof e->message, "stub: a game is alive");
    return MPT_MP4_ERR_STATE;
  }
  g_alive = true;
  g_game = StubGame{};
  *out = reinterpret_cast<MptMp4Game*>(&g_game);
  return MPT_MP4_OK;
}
void stubDestroy(MptMp4Game*) { g_alive = false; }
MptMp4StepResult stubStep(MptMp4Game* g, const MptMp4InputFrame*) {
  ++stub(g)->frame;
  return MPT_MP4_STEP_RUNNING;
}
uint64_t stubFrame(const MptMp4Game* g) { return stub(g)->frame; }
const char* stubFault(const MptMp4Game*) { return ""; }
uint64_t stubHash(const MptMp4Game* g) { return stub(g)->frame * 31 + stub(g)->trap; }
MptMp4Status stubSave(const MptMp4Game* g, uint8_t* buffer, size_t capacity, size_t* size) {
  *size = kStubState;
  if (buffer == nullptr) return MPT_MP4_OK;
  if (capacity < kStubState) return MPT_MP4_ERR_BUFFER;
  std::memset(buffer, 0, kStubState);
  std::memcpy(buffer, &stub(g)->frame, 8);
  buffer[8] = stub(g)->trap;
  return MPT_MP4_OK;
}
MptMp4Status stubCheck(const MptMp4Game*, const uint8_t* data, size_t size, uint64_t* frame, MptMp4Error* e) {
  if (size != kStubState) {
    std::snprintf(e->message, sizeof e->message, "stub: wrong size");
    return MPT_MP4_ERR_STATE;
  }
  std::memcpy(frame, data, 8);
  return MPT_MP4_OK;
}
MptMp4Status stubLoad(MptMp4Game* g, const uint8_t* data, size_t size, MptMp4Error* e) {
  uint64_t frame = 0;
  if (const MptMp4Status s = stubCheck(g, data, size, &frame, e); s != MPT_MP4_OK) return s;
  const uint8_t trap = data[8];
  stub(g)->frame = trap == 1 ? frame + 1 : frame;
  if (trap != 2) return MPT_MP4_OK;
  std::snprintf(e->message, sizeof e->message, "stub: broke halfway");
  return MPT_MP4_ERR_STATE;
}
uint32_t stubFormat() { return 6; }
void stubSetReport(MptMp4Game*, MptMp4ReportFn, void*) {}
#endif

}  // namespace

extern "C" MPT_MP4_EXPORT const MptMp4Api* mpt_mp4_get_api(uint32_t abi_version) {
  if (abi_version != MPT_MP4_ABI_VERSION) return nullptr;
#ifdef MPT_STUB_BIG_IMAGE
  g_big[sizeof g_big - 1] = 1;  // referenced, so the linker keeps it
#endif
  g_api.struct_size = MPT_STUB_API_SIZE;
  g_api.abi_version = MPT_MP4_ABI_VERSION;
#ifdef MPT_STUB_FIXED_COOKIE
  g_api.build_id = MPT_STUB_COOKIE_ID;
#else
  g_api.build_id = MPT_STUB_API_SIZE >= MPT_MP4_API_SIZE_V1_1 ? "stub v1.1" : "stub v1.0";
#endif
  g_api.status = MPT_STUB_API_SIZE >= MPT_MP4_API_SIZE_V1_1 ? &stubStatus : nullptr;
#ifdef MPT_STUB_GAME
  g_api.create = &stubCreate;
  g_api.destroy = &stubDestroy;
  g_api.step = &stubStep;
  g_api.frame = &stubFrame;
  g_api.fault = &stubFault;
  g_api.state_hash = &stubHash;
  g_api.save_state = &stubSave;
  g_api.load_state = &stubLoad;
  g_api.check_state = &stubCheck;
  g_api.state_format = &stubFormat;
  g_api.set_report = &stubSetReport;
#endif
  return &g_api;
}

#else

// Something to export, so the image is an ordinary DLL or shared object, just without the entry point.
extern "C" MPT_MP4_EXPORT int mpt_mp4_stub_without_get_api(void) { return 1; }

#endif
