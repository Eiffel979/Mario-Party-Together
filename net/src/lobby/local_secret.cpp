#include "mpt/net/lobby/local_secret.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace mpt::net::lobby {

namespace {

// "MPTSEC01", the secret, then the first 4 bytes of the SHA-256 of both.
constexpr std::array<std::uint8_t, 8> kMagic{'M', 'P', 'T', 'S', 'E', 'C', '0', '1'};
constexpr std::size_t kCheckAt = kMagic.size() + 32;
constexpr std::size_t kFileSize = kCheckAt + 4;

struct FileBytes {
  std::array<std::uint8_t, kFileSize + 1> data{};  // one more, to notice a longer file
  ~FileBytes() { crypto::wipe(data.data(), data.size()); }
  std::array<std::uint8_t, 4> check() const {
    const auto h = crypto::sha256(std::as_bytes(std::span(data).first(kCheckAt)));
    return {h[0], h[1], h[2], h[3]};
  }
};

std::optional<LocalSecret> parse(const FileBytes& f, std::size_t size) {
  if (size != kFileSize || !std::equal(kMagic.begin(), kMagic.end(), f.data.begin())) return std::nullopt;
  const auto check = f.check();
  if (!std::equal(check.begin(), check.end(), f.data.begin() + kCheckAt)) return std::nullopt;
  crypto::Key32 key{};
  std::copy_n(f.data.begin() + kMagic.size(), key.size(), key.begin());
  LocalSecret s(key);
  crypto::wipe(key.data(), key.size());
  return s;
}

// Written beside the file and moved over it, so a crash leaves the old file or the new one.
bool store(const std::filesystem::path& path, const LocalSecret& secret) {
  FileBytes f;
  std::copy(kMagic.begin(), kMagic.end(), f.data.begin());
  std::copy(secret.bytes().begin(), secret.bytes().end(), f.data.begin() + kMagic.size());
  const auto check = f.check();
  std::copy(check.begin(), check.end(), f.data.begin() + kCheckAt);

  std::array<std::uint8_t, 8> r{};
  crypto::randomBytes(r);
  std::filesystem::path temp = path;
  temp += "." + toHex(r) + ".tmp";  // two copies of the app may start at once
  std::error_code ec;
  bool ok = false;
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (out) {
      // For this user only, before the secret is in it. On Windows the user's own folder does that.
      std::filesystem::permissions(temp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
      out.write(reinterpret_cast<const char*>(f.data.data()), static_cast<std::streamsize>(kFileSize));
      out.close();
      ok = out.good();
    }
  }
  if (ok) {
    std::filesystem::rename(temp, path, ec);
    ok = !ec;
  }
  if (!ok) std::filesystem::remove(temp, ec);
  return ok;
}

}  // namespace

PeerTag makePeerTag(const LocalSecret& secret, const crypto::Key32& host_key) {
  crypto::requireInitialized();
  return crypto::keyedHash16(secret.bytes(), host_key);
}

LoadedSecret loadLocalSecret(const std::filesystem::path& folder) {
  crypto::requireInitialized();
  const std::filesystem::path path = folder / kLocalSecretFile;
  std::error_code ec;
  const bool there = std::filesystem::exists(path, ec) || ec;
  bool may_write = !there;
  if (there) {
    std::ifstream in(path, std::ios::binary);
    if (in) {
      FileBytes f;
      in.read(reinterpret_cast<char*>(f.data.data()), static_cast<std::streamsize>(f.data.size()));
      const auto size = static_cast<std::size_t>(in.gcount());
      if (!in.bad()) {
        if (auto s = parse(f, size)) return LoadedSecret{std::move(*s), true};
        may_write = true;  // damaged
      }
    }
  }
  crypto::Key32 key{};
  crypto::randomBytes(key);
  LoadedSecret out{LocalSecret(key), false};
  crypto::wipe(key.data(), key.size());
  if (may_write) {
    std::filesystem::create_directories(folder, ec);
    out.stored = store(path, out.secret);
  }
  return out;
}

}  // namespace mpt::net::lobby
