#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <span>
#include <string>
#include <system_error>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/lobby/local_secret.h"

using namespace mpt::net;
using namespace mpt::net::lobby;
namespace fs = std::filesystem;

namespace {

struct TempFolder {
  TempFolder() {
    REQUIRE(crypto::initialize());
    std::array<std::uint8_t, 8> r{};
    crypto::randomBytes(r);
    path = fs::temp_directory_path() / ("mpt_secret_" + toHex(r));
  }
  ~TempFolder() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  fs::path file() const { return path / kLocalSecretFile; }
  std::size_t files() const {
    return static_cast<std::size_t>(std::distance(fs::directory_iterator(path), fs::directory_iterator()));
  }
  fs::path path;
};

std::string read(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
void write(const fs::path& p, const std::string& bytes) {
  std::ofstream(p, std::ios::binary | std::ios::trunc) << bytes;
}

}  // namespace

TEST_CASE("peer_tag: BLAKE2b-128 keyed with the secret, over the host's key") {
  REQUIRE(crypto::initialize());
  crypto::Key32 secret{};
  crypto::Key32 host{};
  for (std::size_t i = 0; i < 32; ++i) {
    secret[i] = static_cast<std::uint8_t>(i);
    host[i] = static_cast<std::uint8_t>(0x80 + i);
  }
  // From Python: hashlib.blake2b(host, digest_size=16, key=secret).
  CHECK(toHex(makePeerTag(LocalSecret(secret), host)) == "199b2a0138abe163be427d0b56d0373a");
  // Stable for one room, another for the next room and for another installation.
  const PeerTag tag = makePeerTag(LocalSecret(secret), host);
  CHECK(makePeerTag(LocalSecret(secret), host) == tag);
  auto other_host = host;
  other_host[31] ^= 1;
  CHECK(makePeerTag(LocalSecret(secret), other_host) != tag);
  auto other_secret = secret;
  other_secret[31] ^= 1;
  CHECK(makePeerTag(LocalSecret(other_secret), host) != tag);
}

TEST_CASE("local secret: made once, then always the same") {
  TempFolder t;
  const auto first = loadLocalSecret(t.path / "new" / "folder");  // neither exists yet
  CHECK(first.stored);
  CHECK(first.secret.bytes() != crypto::Key32{});
  const auto again = loadLocalSecret(t.path / "new" / "folder");
  CHECK(again.stored);
  CHECK(again.secret.bytes() == first.secret.bytes());
  const auto other = loadLocalSecret(t.path);  // another installation
  CHECK(other.secret.bytes() != first.secret.bytes());
  CHECK(t.files() == 2);  // the folder and the file: no temporary file stays
}

TEST_CASE("local secret: a damaged file means a new secret, stored in its place") {
  TempFolder t;
  const auto first = loadLocalSecret(t.path);
  REQUIRE(first.stored);
  const std::string good = read(t.file());
  REQUIRE(good.size() == 44);
  auto flipped = [&](std::size_t i) {
    std::string s = good;
    s[i] = static_cast<char>(s[i] ^ 1);
    return s;
  };
  const std::string damaged[] = {"",         good.substr(0, 43), good + "x", flipped(0),          flipped(7),
                                 flipped(8), flipped(39),        flipped(40), flipped(43), std::string(44, '\0')};
  std::set<crypto::Key32> seen{first.secret.bytes()};
  for (std::size_t i = 0; i < std::size(damaged); ++i) {
    CAPTURE(i);
    write(t.file(), damaged[i]);
    const auto fresh = loadLocalSecret(t.path);
    CHECK(fresh.stored);
    CHECK(seen.insert(fresh.secret.bytes()).second);
    CHECK(loadLocalSecret(t.path).secret.bytes() == fresh.secret.bytes());
    CHECK(t.files() == 1);
  }
  // Another kind of file, whole in itself: its checksum fits.
  std::string other = good.substr(0, 40);
  other[7] = '2';
  const auto sum = crypto::sha256(std::as_bytes(std::span(other)));
  for (std::size_t i = 0; i < 4; ++i) other += static_cast<char>(sum[i]);
  write(t.file(), other);
  CHECK(seen.insert(loadLocalSecret(t.path).secret.bytes()).second);
  write(t.file(), good);  // and the undamaged file still works
  CHECK(loadLocalSecret(t.path).secret.bytes() == first.secret.bytes());
}

TEST_CASE("local secret: a damaged file that cannot be replaced leaves no temporary file behind") {
  TempFolder t;
  fs::create_directories(t.path);
  write(t.file(), "damaged");
  std::ifstream held(t.file(), std::ios::binary);  // on Windows nobody can replace it now
  REQUIRE(held);
  const auto s = loadLocalSecret(t.path);
#ifdef _WIN32
  CHECK_FALSE(s.stored);
#else
  CHECK(s.stored);
#endif
  CHECK(t.files() == 1);
}

TEST_CASE("local secret: a folder that takes no file gives a secret for this run only") {
  TempFolder t;
  write(t.path, "a file where the folder should be");
  const auto a = loadLocalSecret(t.path);
  CHECK_FALSE(a.stored);
  CHECK(a.secret.bytes() != crypto::Key32{});
  CHECK(loadLocalSecret(t.path).secret.bytes() != a.secret.bytes());
  fs::remove(t.path);
  // A folder with the file's name cannot be read or replaced either, and is left alone.
  fs::create_directories(t.file() / "inside");
  CHECK_FALSE(loadLocalSecret(t.path).stored);
  CHECK(fs::exists(t.file() / "inside"));
  CHECK(t.files() == 1);
}
