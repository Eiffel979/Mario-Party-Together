// ADR 0014 rules 1 and 4 without game code or a dump: the MP4 state header's ordered refusals
// (mpt/mp4/state_header.h), the stack-guard constant (mpt/mp4/stack_guard.h), and the fixed cookie of a
// stub module read through its load config directory (module_loader.cpp). Synthetic bytes only.
#include <doctest/doctest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "../../runtimes/gc_wii/mp4/host/src/module_loader.h"
#include "mpt/mp4/stack_guard.h"
#include "mpt/mp4/state_header.h"

namespace {

using namespace mpt::mp4;

constexpr const char* kId = "mp4-00112233445566ff";

mpt::Sha256Digest moduleHash() {
  mpt::Sha256Digest d{};
  for (std::size_t i = 0; i < d.size(); ++i) d[i] = static_cast<std::uint8_t>(0x80 + i);
  return d;
}

StateExpectation want() {
  StateExpectation w;
  w.build_id = kId;
  w.format = 6;
  w.guard = stack_guard_constant(kId);
  w.module_sha256 = moduleHash();
  return w;
}

std::vector<std::byte> makeState(StateHeader h, std::size_t body_bytes = 4096) {
  std::vector<std::byte> data(kStateHeaderBytes + body_bytes);
  for (std::size_t i = 0; i < body_bytes; ++i)
    data[kStateHeaderBytes + i] = static_cast<std::byte>((i * 131 + 7) & 0xff);
  write_state_header(data, h, std::span<const std::byte>(data).subspan(kStateHeaderBytes));
  return data;
}

StateHeader good() {
  StateHeader h;
  h.build_id = kId;
  h.format = 6;
  h.guard = stack_guard_constant(kId);
  h.module_sha256 = moduleHash();
  h.frame = 1234;
  return h;
}

std::string refusal(const std::vector<std::byte>& data) {
  std::span<const std::byte> body;
  const mpt::Result r = check_state_header(data, want(), body);
  return r ? std::string() : r.error();
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST_CASE("stack_guard_constant: the build ID's first 8 bytes, 48 bits, never 0 or the CRT default") {
  CHECK(stack_guard_constant("mp4-0123456789abcdef") == 0x0000456789abcdefull);
  CHECK(stack_guard_constant("mp4-0000000000000000") != 0);
  CHECK(stack_guard_constant("mp4-00002b992ddfa232") != kCrtDefaultCookie);
  CHECK(stack_guard_constant("mp4-0123456789abcdef") != stack_guard_constant("mp4-0123456789abcdee"));
  // Not a build_id.cmake ID: still a function of the whole ID.
  CHECK(stack_guard_constant("stub v1.1") != 0);
  CHECK(stack_guard_constant("stub v1.1") == stack_guard_constant("stub v1.1"));
  CHECK((stack_guard_constant("stub v1.1") & ~kCookieMask) == 0);
}

TEST_CASE("a state header round-trips and a good state passes every check") {
  const std::vector<std::byte> data = makeState(good());
  StateHeader h;
  REQUIRE(read_state_header(data, h));
  CHECK(h.build_id == kId);
  CHECK(h.platform == kThisPlatform);
  CHECK(h.format == 6);
  CHECK(h.frame == 1234);
  CHECK(h.raw_size == 4096);
  CHECK(h.module_sha256 == moduleHash());
  std::span<const std::byte> body;
  CHECK(check_state_header(data, want(), body));
  CHECK(body.size() == 4096);
  CHECK(body.data() == data.data() + kStateHeaderBytes);
}

TEST_CASE("check_state_header refuses each mismatch, in ADR 0014 rule 4's order") {
  SUBCASE("no header (an older format)") {
    std::vector<std::byte> data(64);
    CHECK(has(refusal(data), "build fingerprint"));
  }
  SUBCASE("another build") {
    StateHeader h = good();
    h.build_id = "mp4-ffffffffffffffff";
    CHECK(has(refusal(makeState(h)), "build fingerprint: the state is from build mp4-ffffffffffffffff"));
  }
  SUBCASE("another platform") {
    StateHeader h = good();
    h.platform = kThisPlatform == kPlatformWindowsX64 ? kPlatformLinuxX64 : kPlatformWindowsX64;
    CHECK(has(refusal(makeState(h)), "build fingerprint"));
  }
  SUBCASE("the same build ID from a module with other bytes") {
    for (const std::size_t i : {std::size_t{0}, std::size_t{31}}) {
      StateHeader h = good();
      h.module_sha256[i] ^= 1;
      CHECK(has(refusal(makeState(h)), "build fingerprint: the state is from a game module with other bytes"));
    }
  }
  SUBCASE("the order: other module bytes win over a wrong format") {
    StateHeader h = good();
    h.module_sha256[7] ^= 1;
    h.format = 5;
    h.guard = 0;
    CHECK(has(refusal(makeState(h)), "other bytes"));
  }
  SUBCASE("a header of format 5, 32 bytes shorter") {
    std::vector<std::byte> data = makeState(good());
    data[4] = std::byte{128};
    CHECK(has(refusal(data), "build fingerprint: not an MP4 save state with a format 6 header"));
  }
  SUBCASE("another format, the fingerprint matching") {
    StateHeader h = good();
    h.format = 4;
    CHECK(has(refusal(makeState(h)), "state format 4, this build reads 6"));
  }
  SUBCASE("another guard constant") {
    StateHeader h = good();
    h.guard ^= 1;
    CHECK(has(refusal(makeState(h)), "stack guard"));
  }
  SUBCASE("a body cut short") {
    std::vector<std::byte> data = makeState(good());
    data.pop_back();
    CHECK(has(refusal(data), "raw size"));
  }
  SUBCASE("one body byte changed") {
    std::vector<std::byte> data = makeState(good());
    data[kStateHeaderBytes + 100] ^= std::byte{1};
    CHECK(has(refusal(data), "SHA-256"));
  }
  SUBCASE("the order: a wrong build wins over every later mismatch") {
    StateHeader h = good();
    h.build_id = "mp4-ffffffffffffffff";
    h.format = 4;
    h.guard = 0;
    std::vector<std::byte> data = makeState(h);
    data.pop_back();
    CHECK(has(refusal(data), "build fingerprint"));
  }
  SUBCASE("the order: a wrong format wins over the guard, the size and the digest") {
    StateHeader h = good();
    h.format = 7;
    h.guard = 0;
    std::vector<std::byte> data = makeState(h);
    data[kStateHeaderBytes] ^= std::byte{1};
    CHECK(has(refusal(data), "state format 7"));
  }
}

#if defined(_WIN32) && defined(_M_X64)
TEST_CASE("a module's fixed cookie is read through its load config directory") {
  namespace fs = std::filesystem;
  std::string error;
  CHECK_FALSE(loaded_module_cookie().has_value());  // nothing loaded
  const fs::path stub(reinterpret_cast<const char8_t*>(MPT_STUB_COOKIE));
  const MptMp4Api* api = load_module(stub, static_cast<std::uintptr_t>(MPT_MP4_MODULE_BASE), error);
  REQUIRE_MESSAGE(api != nullptr, error);
  CHECK(std::string(api->build_id) == MPT_STUB_COOKIE_ID);
  const std::optional<std::uint64_t> cookie = loaded_module_cookie();
  REQUIRE(cookie.has_value());
  // Neither the CRT nor the loader replaced it: every process sees this value.
  CHECK(*cookie == stack_guard_constant(MPT_STUB_COOKIE_ID));
  release_module();
  CHECK(shutdown_module(error));

  // A stub with the CRT's own cookie: random per process, so Mp4Runtime::boot would refuse it.
  const fs::path plain(reinterpret_cast<const char8_t*>(MPT_STUB_V11));
  api = load_module(plain, static_cast<std::uintptr_t>(MPT_MP4_MODULE_BASE), error);
  REQUIRE_MESSAGE(api != nullptr, error);
  REQUIRE(loaded_module_cookie().has_value());
  CHECK(*loaded_module_cookie() != stack_guard_constant(api->build_id));
  CHECK(*loaded_module_cookie() != kCrtDefaultCookie);
  release_module();
  CHECK(shutdown_module(error));
}
#endif
