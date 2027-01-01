// Mp4Runtime's load path (runtimes/gc_wii/mp4/host/src/state_load.h) on a fake module API table: no
// module, no dump, made-up bytes. ADR 0014 rule 4 says every refusal comes before any byte of the
// running game changes, so each refusal below also checks that the fake game's live bytes, its frame
// and its load count are as they were. The fake body is [u64 frame][payload]; the fake game is at a
// later frame than every body, as when a peer loads a state from an earlier frame.
#include <doctest/doctest.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../runtimes/gc_wii/mp4/host/src/state_load.h"

namespace {

using namespace mpt;
using namespace mpt::mp4;

constexpr const char* kId = "mp4-0123456789abcdef";

struct FakeGame {
  std::vector<std::byte> live;  // what the game holds: the last loaded body
  std::uint64_t frame = 0;
  int loads = 0;
};

FakeGame* fake(MptMp4Game* g) { return reinterpret_cast<FakeGame*>(g); }
const FakeGame* fake(const MptMp4Game* g) { return reinterpret_cast<const FakeGame*>(g); }

std::uint64_t bodyFrame(const std::uint8_t* data, std::size_t size) {
  std::uint64_t f = 0;
  if (size >= 8) std::memcpy(&f, data, 8);
  return f;
}

std::uint64_t fakeFrame(const MptMp4Game* g) { return fake(g)->frame; }
std::uint32_t fakeFormat() { return 6; }

// The hash of the module file "this process loaded".
Sha256Digest moduleHash() {
  Sha256Digest d{};
  d.fill(0x5C);
  return d;
}

// load_state_checked as Mp4Runtime calls it.
Result load(const MptMp4Api& api, FakeGame& g, const SaveState& s, bool* faulted = nullptr) {
  return load_state_checked(&api, reinterpret_cast<MptMp4Game*>(&g), moduleHash(), s, faulted);
}

MptMp4Status fakeLoad(MptMp4Game* g, const std::uint8_t* data, std::size_t size, MptMp4Error* e) {
  if (size < 8) {
    std::snprintf(e->message, sizeof e->message, "fake: too small");
    return MPT_MP4_ERR_STATE;
  }
  FakeGame* f = fake(g);
  f->live.assign(reinterpret_cast<const std::byte*>(data), reinterpret_cast<const std::byte*>(data) + size);
  f->frame = bodyFrame(data, size);
  ++f->loads;
  return MPT_MP4_OK;
}

MptMp4Status fakeCheck(const MptMp4Game*, const std::uint8_t* data, std::size_t size, std::uint64_t* frame,
                       MptMp4Error* e) {
  if (size < 8) {
    std::snprintf(e->message, sizeof e->message, "fake: too small");
    return MPT_MP4_ERR_STATE;
  }
  *frame = bodyFrame(data, size);
  return MPT_MP4_OK;
}

MptMp4Api fakeApi() {
  MptMp4Api api{};
  api.struct_size = sizeof api;
  api.abi_version = MPT_MP4_ABI_VERSION;
  api.build_id = kId;
  api.frame = &fakeFrame;
  api.load_state = &fakeLoad;
  api.state_format = &fakeFormat;
  api.check_state = &fakeCheck;
  return api;
}

std::vector<std::byte> body(std::uint64_t frame, std::size_t payload = 1024) {
  std::vector<std::byte> b(8 + payload);
  std::memcpy(b.data(), &frame, 8);
  for (std::size_t i = 0; i < payload; ++i) b[8 + i] = static_cast<std::byte>((i * 7 + frame) & 0xff);
  return b;
}

// A state whose header says `header_frame` around `b`, with a correct digest.
SaveState stateOf(const std::vector<std::byte>& b, std::uint64_t header_frame) {
  SaveState s;
  s.title = TitleId::mp4;
  s.format_version = 6;
  s.frame = header_frame;
  s.data.resize(kStateHeaderBytes + b.size());
  std::memcpy(s.data.data() + kStateHeaderBytes, b.data(), b.size());
  StateHeader h;
  h.build_id = kId;
  h.format = 6;
  h.module_sha256 = moduleHash();
  h.guard = stack_guard_constant(kId);
  h.frame = header_frame;
  write_state_header(s.data, h, std::span<const std::byte>(s.data).subspan(kStateHeaderBytes));
  return s;
}

// The fake game at frame 4,000, as the live game of qa's reproduction.
FakeGame running() {
  FakeGame g;
  g.live = body(4000);
  g.frame = 4000;
  return g;
}

void requireUnchanged(const FakeGame& g, const FakeGame& before) {
  CHECK(g.loads == before.loads);
  CHECK(g.frame == before.frame);
  CHECK(g.live == before.live);  // every live byte
}

}  // namespace

TEST_CASE("load_state_checked loads a good state from an earlier frame") {
  const MptMp4Api api = fakeApi();
  FakeGame g = running();
  REQUIRE(load(api, g, stateOf(body(1500), 1500)));
  CHECK(g.loads == 1);
  CHECK(g.frame == 1500);
  CHECK(g.live == body(1500));
}

TEST_CASE("a header frame that is not the body's frame is refused before anything changes (qa's case a)") {
  // A state from frame 1,500 whose header and SaveState::frame both say 1,505: the body and its digest
  // are untouched, so every header check passes.
  const MptMp4Api api = fakeApi();
  FakeGame g = running();
  const FakeGame before = g;
  const Result r = load(api, g, stateOf(body(1500), 1505));
  CHECK_FALSE(r);
  requireUnchanged(g, before);
}

TEST_CASE("a body whose own frame was changed, digest recomputed, is refused before anything changes (qa's case b)") {
  // The body says 1,505 (the module trailer's frame_base moved), the header and SaveState say 1,500,
  // and the SHA-256 matches the changed body.
  const MptMp4Api api = fakeApi();
  FakeGame g = running();
  const FakeGame before = g;
  std::vector<std::byte> b = body(1500);
  const std::uint64_t moved = 1505;
  std::memcpy(b.data(), &moved, 8);
  const Result r = load(api, g, stateOf(b, 1500));
  CHECK_FALSE(r);
  requireUnchanged(g, before);
}

TEST_CASE("the header must match SaveState's frame and format, before anything changes") {
  const MptMp4Api api = fakeApi();
  FakeGame g = running();
  const FakeGame before = g;
  SaveState s = stateOf(body(1500), 1500);
  s.frame = 1501;
  CHECK_FALSE(load(api, g, s));
  requireUnchanged(g, before);
  s = stateOf(body(1500), 1500);
  s.format_version = 4;
  CHECK_FALSE(load(api, g, s));
  requireUnchanged(g, before);
}

TEST_CASE("every header refusal leaves the game as it was") {
  const MptMp4Api api = fakeApi();
  FakeGame g = running();
  const FakeGame before = g;
  SaveState s = stateOf(body(1500), 1500);
  s.data[kStateHeaderBytes + 20] ^= std::byte{1};  // digest no longer matches
  CHECK_FALSE(load(api, g, s));
  requireUnchanged(g, before);
  s = stateOf(body(1500), 1500);
  s.data.push_back(std::byte{0});  // raw size
  CHECK_FALSE(load(api, g, s));
  requireUnchanged(g, before);
  // A state another module wrote: this process loaded a file with other bytes.
  s = stateOf(body(1500), 1500);
  Sha256Digest other = moduleHash();
  other[0] ^= 1;
  CHECK_FALSE(load_state_checked(&api, reinterpret_cast<MptMp4Game*>(&g), other, s));
  requireUnchanged(g, before);
}

TEST_CASE("a module without check_state, or whose check refuses, is never asked to load") {
  MptMp4Api api = fakeApi();
  api.check_state = nullptr;
  FakeGame g = running();
  const FakeGame before = g;
  CHECK_FALSE(load(api, g, stateOf(body(1500), 1500)));
  requireUnchanged(g, before);
  api = fakeApi();
  api.struct_size = MPT_MP4_API_SIZE_V1_4;
  CHECK_FALSE(load(api, g, stateOf(body(1500), 1500)));
  requireUnchanged(g, before);
  api = fakeApi();
  const SaveState tiny = stateOf(std::vector<std::byte>(4), 1500);  // fakeCheck refuses under 8 bytes
  bool faulted = true;
  CHECK_FALSE(load(api, g, tiny, &faulted));
  CHECK_FALSE(faulted);
  requireUnchanged(g, before);
}

// A module whose load_state does not land on the frame its check_state reported: a broken module.
std::uint64_t offByOne(const MptMp4Game* g) { return fake(g)->frame + 1; }

TEST_CASE("a load that ends on the wrong frame after the checks passed is a fault, not a refusal") {
  MptMp4Api api = fakeApi();
  api.frame = &offByOne;
  FakeGame g = running();
  bool faulted = false;
  CHECK_FALSE(load(api, g, stateOf(body(1500), 1500), &faulted));
  CHECK(faulted);
  // Both frames are named (#186).
  const Result r = load(api, g, stateOf(body(1500), 1500), &faulted);
  CHECK(r.error().find("at frame 1501") != std::string::npos);
  CHECK(r.error().find("the state at 1500") != std::string::npos);
}

TEST_CASE("check_module_cookie refuses a missing or wrong cookie and accepts the build's constant") {
  CHECK(check_module_cookie(kId, stack_guard_constant(kId)));
  const Result wrong = check_module_cookie(kId, stack_guard_constant(kId) ^ 1);
  CHECK_FALSE(wrong);
  CHECK(wrong.error().find("stack guard") != std::string::npos);
  CHECK_FALSE(check_module_cookie(kId, std::nullopt));
  CHECK_FALSE(check_module_cookie(kId, kCrtDefaultCookie));
}
