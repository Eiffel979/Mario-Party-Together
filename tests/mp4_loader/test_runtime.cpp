// Mp4Runtime and the shell's load_module hook on a stub module with a synthetic game behind its table
// (stub_module.cpp, MPT_STUB_GAME), installed in a build folder like the real one. No game code, no dump.
#include <doctest/doctest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

#include "../../runtimes/gc_wii/mp4/host/src/module_loader.h"
#include "../../runtimes/gc_wii/mp4/host/src/title_module.h"
#include "mpt/mp4/runtime.h"
#include "mpt/mp4/stack_guard.h"
#include "mpt/mp4/state_header.h"

namespace {

namespace fs = std::filesystem;
using namespace mpt;
using namespace mpt::mp4;

fs::path utf8Path(const char* s) { return fs::path(reinterpret_cast<const char8_t*>(s)); }
bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

#if defined(_WIN32)
constexpr const char* kFile = "mp4_game.dll";
#else
constexpr const char* kFile = "mp4_game.so";
#endif

// <build_dir>/module as the recipe installs it: the module and its build ID. The module is unloaded and
// the folder removed at the end, so every case starts with nothing loaded.
struct Installed {
  VerifiedDump dump;
  Installed(const char* stub, const char* build_id) {
    static int count = 0;
    std::error_code ec;
    dump.title = TitleId::mp4;
    dump.build_dir = utf8Path(stub).parent_path() / ("mpt_runtime_test_" + std::to_string(count++));
    fs::remove_all(dump.build_dir, ec);
    fs::create_directories(dump.build_dir / "module");
    fs::copy_file(utf8Path(stub), module());
    std::ofstream(dump.build_dir / "module" / "mp4_game_build_id.txt") << "build_id " << build_id << "\n";
  }
  ~Installed() {
    std::string error;
    CHECK_MESSAGE(shutdown_module(error), error);
    std::error_code ec;
    fs::remove_all(dump.build_dir, ec);
  }
  Installed(const Installed&) = delete;
  Installed& operator=(const Installed&) = delete;
  fs::path module() const { return dump.build_dir / "module" / kFile; }
};

// `s` with its body and header changed and the digest made right again.
SaveState changed(SaveState s, const std::function<void(StateHeader&, std::vector<std::byte>&)>& change) {
  StateHeader h;
  REQUIRE(read_state_header(s.data, h));
  std::vector<std::byte> body(s.data.begin() + static_cast<std::ptrdiff_t>(kStateHeaderBytes), s.data.end());
  change(h, body);
  s.data.resize(kStateHeaderBytes);
  s.data.insert(s.data.end(), body.begin(), body.end());
  write_state_header(s.data, h, body);
  return s;
}

SaveState withTrap(const SaveState& s, std::uint8_t trap) {
  return changed(s, [&](StateHeader&, std::vector<std::byte>& body) { body[8] = std::byte{trap}; });
}

void stepTo(Mp4Runtime& runtime, std::uint64_t from, std::uint64_t to) {
  for (std::uint64_t f = from; f < to; ++f) {
    InputFrame in{};
    in.frame = f;
    runtime.stepFrame(in);
  }
}

}  // namespace

TEST_CASE("the load_module hook returns the loaded file's hash and leaves no hold") {
  const Installed installed(MPT_STUB_GAME, MPT_STUB_COOKIE_ID);
  const std::variant<Sha256Digest, Result> first = load_title_module(installed.dump);
  REQUIRE(std::holds_alternative<Sha256Digest>(first));
  CHECK(loaded_module_sha256() == std::get<Sha256Digest>(first));
  CHECK(loaded_module_build_id() == MPT_STUB_COOKIE_ID);
  const std::variant<Sha256Digest, Result> again = load_title_module(installed.dump);
  REQUIRE(std::holds_alternative<Sha256Digest>(again));
  CHECK(std::get<Sha256Digest>(again) == std::get<Sha256Digest>(first));

  // A runtime booted afterwards runs that module, and its states carry the hash.
  {
    Mp4Runtime runtime;
    REQUIRE(runtime.boot(installed.dump, RuntimeConfig{}));
    StateHeader h;
    REQUIRE(read_state_header(runtime.saveState().data, h));
    CHECK(h.module_sha256 == std::get<Sha256Digest>(first));
    std::string held;
    CHECK_FALSE(shutdown_module(held));  // the runtime's hold, not the hook's
  }
  // Installed's destructor checks that shutdown_module unloads: no hold is left.
}

TEST_CASE("the load_module hook reports why it cannot load") {
  Installed installed(MPT_STUB_GAME, "mp4-ffffffffffffffff");
  const std::variant<Sha256Digest, Result> other_build = load_title_module(installed.dump);
  REQUIRE(std::holds_alternative<Result>(other_build));
  CHECK_FALSE(std::get<Result>(other_build));
  CHECK(has(std::get<Result>(other_build).error(), "build the title again"));
  VerifiedDump missing = installed.dump;
  missing.build_dir /= "nowhere";
  REQUIRE(std::holds_alternative<Result>(load_title_module(missing)));
  VerifiedDump mp5 = installed.dump;
  mp5.title = TitleId::mp5;
  REQUIRE(std::holds_alternative<Result>(load_title_module(mp5)));
  CHECK_FALSE(loaded_module_sha256().has_value());
}

#if defined(_WIN32) && defined(_M_X64)
TEST_CASE("a module without its build's stack guard is refused by boot and by the hook (ADR 0014 rule 1)") {
  const Installed installed(MPT_STUB_GAME_NO_COOKIE, "stub v1.1");
  Mp4Runtime runtime;
  const Result r = runtime.boot(installed.dump, RuntimeConfig{});
  CHECK_FALSE(r);
  CHECK(has(r.error(), "stack guard"));
  CHECK(runtime.saveState().data.empty());  // no game was created
  const std::variant<Sha256Digest, Result> hook = load_title_module(installed.dump);
  REQUIRE(std::holds_alternative<Result>(hook));
  CHECK(has(std::get<Result>(hook).error(), "stack guard"));
}
#endif

TEST_CASE("a state from a module with other bytes is refused and the game runs on unchanged") {
  const Installed installed(MPT_STUB_GAME, MPT_STUB_COOKIE_ID);
  Mp4Runtime runtime;
  REQUIRE(runtime.boot(installed.dump, RuntimeConfig{}));
  stepTo(runtime, 0, 10);
  const SaveState early = runtime.saveState();
  stepTo(runtime, 10, 25);
  const SaveState live = runtime.saveState();
  const SaveState foreign = changed(early, [](StateHeader& h, std::vector<std::byte>&) { h.module_sha256[31] ^= 1; });
  const Result r = runtime.loadState(foreign);
  CHECK_FALSE(r);
  CHECK(has(r.error(), "build fingerprint"));
  CHECK(has(r.error(), "other bytes"));
  CHECK(runtime.saveState().data == live.data);
  CHECK(runtime.status().status == RuntimeStatus::running);
  CHECK(runtime.loadState(early));  // the same state with its own hash loads
  CHECK(runtime.saveState().data == early.data);
}

TEST_CASE("a load that breaks after its checks faults the runtime, names the reason, and saves nothing") {
  const Installed installed(MPT_STUB_GAME, MPT_STUB_COOKIE_ID);
  Mp4Runtime runtime;
  REQUIRE(runtime.boot(installed.dump, RuntimeConfig{}));
  stepTo(runtime, 0, 10);
  const SaveState good = runtime.saveState();
  std::string want;
  std::uint8_t trap = 0;
  SUBCASE("the game ends on another frame: both are named") {
    trap = 1;
    want = "the game is at frame 11, the state at 10";
  }
  SUBCASE("the module reports an error after it has written") {
    trap = 2;
    want = "stub: broke halfway";
  }
  const Result r = runtime.loadState(withTrap(good, trap));
  CHECK_FALSE(r);
  CHECK(has(r.error(), want));
  CHECK(runtime.status().status == RuntimeStatus::faulted);
  CHECK(has(runtime.status().message, want));
  // The module knows nothing of the fault, so a state saved now would load as a running game.
  CHECK(runtime.saveState().data.empty());
  const std::uint64_t hash = runtime.stateHash();
  stepTo(runtime, 11, 12);
  CHECK(runtime.stateHash() == hash);  // a faulted runtime does not step
  // An empty state is refused like any other; a whole good one brings the game back.
  CHECK_FALSE(runtime.loadState(runtime.saveState()));
  CHECK(runtime.status().status == RuntimeStatus::faulted);
  REQUIRE(runtime.loadState(good));
  CHECK(runtime.status().status == RuntimeStatus::running);
  CHECK(runtime.saveState().data == good.data);
}
