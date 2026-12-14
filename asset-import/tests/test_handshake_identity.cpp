// P2-20: the netplay handshake identity. Synthetic data only, never a real dump or build.
#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

#include "mpt/asset_import/build.h"
#include "mpt/asset_import/handshake_identity.h"

namespace {

namespace fs = std::filesystem;
using namespace mpt;
using namespace mpt::asset_import;

const std::string kDumpA(64, 'a');
const std::string kDumpB(64, 'b');

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

BuildManifest synthetic_manifest() {
  BuildManifest m;
  m.key = std::string(64, 'c');
  m.recipe = "mp4";
  m.recipe_version = 1;
  m.runtime_build_version = "mp4-0123456789abcdef";
  m.dump_sha256 = kDumpA;
  m.game_version = "SYNTH01_00";
  m.sources = {{"gamesrc", std::string(40, '1'), "fetched", true, ""}};
  m.unpinned = false;
  m.toolchain = {"clang", "22.1.3", "x86_64-synthetic-none"};
  return m;
}

HandshakeIdentity identity() {
  return {TitleId::mp4, kDumpA, "mp4-0123456789abcdef", "windows-x86_64", false};
}

struct BuildDir {
  fs::path path;
  explicit BuildDir(const std::string& name) : path(fs::path(MPT_ASSET_IMPORT_TEST_TMP) / name) {
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path);
  }
  ~BuildDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  void write_manifest(const std::string& text) const {
    std::ofstream(path / "manifest.json", std::ios::binary) << text;
  }
};

TEST_CASE("current_platform names the OS and architecture") {
  const std::string platform(current_platform());
  CHECK(platform.find('-') != std::string::npos);
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  CHECK(platform == "windows-x86_64");
#elif defined(__linux__) && defined(__x86_64__)
  CHECK(platform == "linux-x86_64");
#endif
}

TEST_CASE("the identity comes from the build manifest") {
  std::string error;
  const auto id = handshake_identity(TitleId::mp4, synthetic_manifest(), error);
  REQUIRE_MESSAGE(id.has_value(), error);
  CHECK(id->title == TitleId::mp4);
  CHECK(id->dump_sha256 == kDumpA);
  CHECK(id->build_id == "mp4-0123456789abcdef");
  CHECK(id->platform == current_platform());
  CHECK_FALSE(id->unpinned);
}

TEST_CASE("an unpinned build keeps its flag") {
  BuildManifest m = synthetic_manifest();
  m.unpinned = true;
  std::string error;
  const auto id = handshake_identity(TitleId::mp4, m, error);
  REQUIRE(id.has_value());
  CHECK(id->unpinned);
}

TEST_CASE("a manifest of another title or with bad fields gives no identity") {
  std::string error;
  CHECK_FALSE(handshake_identity(TitleId::mp5, synthetic_manifest(), error).has_value());
  CHECK(contains(error, "mp4 build"));

  BuildManifest m = synthetic_manifest();
  for (const char* recipe : {"", "fake", "MP4", "mp4 "}) {
    CAPTURE(recipe);
    m.recipe = recipe;
    CHECK_FALSE(handshake_identity(TitleId::mp4, m, error).has_value());
    CHECK(contains(error, "does not name a game build"));
  }

  m = synthetic_manifest();
  m.dump_sha256 = "ABC";
  CHECK_FALSE(handshake_identity(TitleId::mp4, m, error).has_value());

  for (const char* bad : {"", "mp4 1234", "C:/cache/mp4", "..\\x"}) {
    CAPTURE(bad);
    m = synthetic_manifest();
    m.runtime_build_version = bad;
    CHECK_FALSE(handshake_identity(TitleId::mp4, m, error).has_value());
  }
}

TEST_CASE("the identity of a verified dump is read from its build folder") {
  BuildDir dir("identity_ok");
  dir.write_manifest(synthetic_manifest().to_json());
  const VerifiedDump dump{TitleId::mp4, "USA", "1.0", kDumpA, dir.path};
  std::string error;
  const auto id = handshake_identity(dump, error);
  REQUIRE_MESSAGE(id.has_value(), error);
  CHECK(id->build_id == "mp4-0123456789abcdef");
  // No path or user name leaks into the identity.
  for (const std::string* field : {&id->dump_sha256, &id->build_id, &id->platform}) {
    CHECK(field->find('/') == std::string::npos);
    CHECK(field->find('\\') == std::string::npos);
  }
}

TEST_CASE("a verified dump without a usable build gives no identity") {
  std::string error;
  CHECK_FALSE(handshake_identity(VerifiedDump{TitleId::mp4, "USA", "1.0", kDumpA, {}}, error).has_value());
  CHECK(contains(error, "not been built"));

  BuildDir missing("identity_missing");
  CHECK_FALSE(handshake_identity(VerifiedDump{TitleId::mp4, "USA", "1.0", kDumpA, missing.path}, error).has_value());

  BuildDir broken("identity_broken");
  broken.write_manifest("{ not json");
  CHECK_FALSE(handshake_identity(VerifiedDump{TitleId::mp4, "USA", "1.0", kDumpA, broken.path}, error).has_value());

  BuildDir other("identity_other_dump");
  other.write_manifest(synthetic_manifest().to_json());
  CHECK_FALSE(handshake_identity(VerifiedDump{TitleId::mp4, "USA", "1.0", kDumpB, other.path}, error).has_value());
  CHECK(contains(error, "another dump"));
}

TEST_CASE("equal identities may join") {
  CHECK(compare_identities(identity(), identity()).empty());
}

TEST_CASE("each field difference is a named mismatch") {
  struct Case {
    const char* name;
    void (*change)(HandshakeIdentity&);
    IdentityMismatch expected;
    const char* message_part;
  };
  const Case cases[] = {
      {"title", [](HandshakeIdentity& p) { p.title = TitleId::mp5; }, IdentityMismatch::title, "running mp5"},
      {"dump", [](HandshakeIdentity& p) { p.dump_sha256 = kDumpB; }, IdentityMismatch::dump, "bbbbbbbbbbbb"},
      {"build_id", [](HandshakeIdentity& p) { p.build_id = "mp4-ffffffffffffffff"; }, IdentityMismatch::build_id,
       "mp4-ffffffffffffffff"},
      {"platform", [](HandshakeIdentity& p) { p.platform = "linux-x86_64"; }, IdentityMismatch::platform,
       "linux-x86_64"},
      {"peer unpinned", [](HandshakeIdentity& p) { p.unpinned = true; }, IdentityMismatch::peer_unpinned,
       "other player's game build"},
  };
  for (const Case& c : cases) {
    CAPTURE(c.name);
    HandshakeIdentity peer = identity();
    c.change(peer);
    const auto mismatches = compare_identities(identity(), peer);
    REQUIRE(mismatches.size() == 1);
    CHECK(mismatches[0] == c.expected);
    CHECK(contains(describe_mismatch(mismatches[0], identity(), peer), c.message_part));
  }
}

TEST_CASE("an unpinned build never joins, even an identical one") {
  HandshakeIdentity local = identity();
  local.unpinned = true;
  const HandshakeIdentity peer = local;
  const auto mismatches = compare_identities(local, peer);
  CHECK(std::find(mismatches.begin(), mismatches.end(), IdentityMismatch::local_unpinned) != mismatches.end());
  CHECK(std::find(mismatches.begin(), mismatches.end(), IdentityMismatch::peer_unpinned) != mismatches.end());
  CHECK(contains(describe_mismatch(IdentityMismatch::local_unpinned, local, peer), "Your game build"));
}

TEST_CASE("peer-supplied text is escaped and capped in messages") {
  HandshakeIdentity peer = identity();
  peer.build_id = std::string("mp4-\x1b[2J\n\r\0evil", 15) + "\xff\x7f";
  peer.platform = std::string(500, 'w');
  peer.dump_sha256 = std::string("\x01\x02") + std::string(62, 'c');
  const std::string build = describe_mismatch(IdentityMismatch::build_id, identity(), peer);
  CHECK(contains(build, "mp4-\\x1b[2J\\x0a\\x0d\\x00evil\\xff\\x7f"));
  const std::string platform = describe_mismatch(IdentityMismatch::platform, identity(), peer);
  CHECK(contains(platform, std::string(61, 'w') + "..."));
  CHECK_FALSE(contains(platform, std::string(62, 'w')));
  const std::string dump = describe_mismatch(IdentityMismatch::dump, identity(), peer);
  CHECK(contains(dump, "\\x01\\x02cccccccccc"));
  // A long run of escapes is cut between escapes, never inside one, within 64 characters.
  peer.build_id = std::string(100, '\x01');
  const std::string cut = describe_mismatch(IdentityMismatch::peer_unpinned, identity(), peer);
  const std::size_t start = cut.find('(') + 1;
  const std::string field = cut.substr(start, cut.find(")") - start);
  CHECK(field.size() <= 64);
  CHECK(field == [] {
    std::string expected;
    for (int i = 0; i < 15; ++i) expected += "\\x01";
    return expected + "...";
  }());
  for (const std::string& message : {build, platform, dump, cut}) {
    for (const char c : message) {
      const auto byte = static_cast<unsigned char>(c);
      CHECK((byte >= 0x20 && byte < 0x7F));
    }
  }
}

TEST_CASE("every mismatch is reported, not only the first") {
  const HandshakeIdentity peer{TitleId::mp5, kDumpB, "mp5-1", "linux-x86_64", true};
  CHECK(compare_identities(identity(), peer).size() == 5);
}

}  // namespace
