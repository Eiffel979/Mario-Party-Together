#include "mpt/asset_import/handshake_identity.h"

#include <fstream>
#include <iterator>

#include "mpt/asset_import/build.h"

namespace mpt::asset_import {
namespace {

namespace fs = std::filesystem;

bool is_sha256_hex(std::string_view text) {
  if (text.size() != 64) return false;
  for (const char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// A build_id goes on the wire and into messages: printable ASCII without spaces or path separators.
bool is_plain_id(std::string_view text) {
  if (text.empty() || text.size() > 128) return false;
  for (const char c : text) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' ||
                    c == '_' || c == '.';
    if (!ok) return false;
  }
  return true;
}

std::string short_hash(const std::string& sha256) { return sha256.substr(0, 12); }

}  // namespace

std::string_view current_platform() {
#if defined(_WIN32)
#define MPT_PLATFORM_OS "windows"
#elif defined(__linux__)
#define MPT_PLATFORM_OS "linux"
#elif defined(__APPLE__)
#define MPT_PLATFORM_OS "macos"
#else
#define MPT_PLATFORM_OS "unknown"
#endif
#if defined(_M_X64) || defined(__x86_64__)
#define MPT_PLATFORM_ARCH "x86_64"
#elif defined(_M_ARM64) || defined(__aarch64__)
#define MPT_PLATFORM_ARCH "arm64"
#else
#define MPT_PLATFORM_ARCH "unknown"
#endif
  return MPT_PLATFORM_OS "-" MPT_PLATFORM_ARCH;
#undef MPT_PLATFORM_OS
#undef MPT_PLATFORM_ARCH
}

std::optional<HandshakeIdentity> handshake_identity(TitleId title, const BuildManifest& manifest,
                                                    std::string& error) {
  if (const std::optional<TitleId> recipe_title = parse_title_id(manifest.recipe);
      recipe_title && *recipe_title != title) {
    error = "The build is a " + manifest.recipe + " build, not a " + std::string(to_string(title)) + " build.";
    return std::nullopt;
  }
  if (!is_sha256_hex(manifest.dump_sha256)) {
    error = "The build manifest has no valid dump SHA-256.";
    return std::nullopt;
  }
  if (!is_plain_id(manifest.runtime_build_version)) {
    error = "The build manifest has no valid build ID.";
    return std::nullopt;
  }
  return HandshakeIdentity{title, manifest.dump_sha256, manifest.runtime_build_version,
                           std::string(current_platform()), manifest.unpinned};
}

std::optional<HandshakeIdentity> handshake_identity(const VerifiedDump& dump, std::string& error) {
  if (dump.build_dir.empty()) {
    error = "The game has not been built. Build it before playing online.";
    return std::nullopt;
  }
  std::ifstream in(dump.build_dir / "manifest.json", std::ios::binary);
  if (!in) {
    error = "The build folder has no manifest. Build the game again.";
    return std::nullopt;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::optional<BuildManifest> manifest = BuildManifest::parse(text, error);
  if (!manifest) return std::nullopt;
  if (manifest->dump_sha256 != dump.sha256) {
    error = "The build folder holds a build of another dump. Build the game again.";
    return std::nullopt;
  }
  return handshake_identity(dump.title, *manifest, error);
}

std::vector<IdentityMismatch> compare_identities(const HandshakeIdentity& local, const HandshakeIdentity& peer) {
  std::vector<IdentityMismatch> out;
  if (local.unpinned) out.push_back(IdentityMismatch::local_unpinned);
  if (peer.unpinned) out.push_back(IdentityMismatch::peer_unpinned);
  if (local.title != peer.title) out.push_back(IdentityMismatch::title);
  if (local.dump_sha256 != peer.dump_sha256) out.push_back(IdentityMismatch::dump);
  if (local.build_id != peer.build_id) out.push_back(IdentityMismatch::build_id);
  if (local.platform != peer.platform) out.push_back(IdentityMismatch::platform);
  return out;
}

std::string describe_mismatch(IdentityMismatch mismatch, const HandshakeIdentity& local,
                              const HandshakeIdentity& peer) {
  switch (mismatch) {
    case IdentityMismatch::local_unpinned:
      return "Your game build (" + local.build_id +
             ") is a developer build from unpinned sources, and those never play online.";
    case IdentityMismatch::peer_unpinned:
      return "The other player's game build (" + peer.build_id +
             ") is a developer build from unpinned sources, and those never play online.";
    case IdentityMismatch::title:
      return "The other player is running " + std::string(to_string(peer.title)) + ", and you are running " +
             std::string(to_string(local.title)) + ".";
    case IdentityMismatch::dump:
      return "The other player's game dump (" + short_hash(peer.dump_sha256) + ") differs from yours (" +
             short_hash(local.dump_sha256) + "). Both players need the same region and revision.";
    case IdentityMismatch::build_id:
      return "The other player's game build (" + peer.build_id + ") differs from yours (" + local.build_id +
             "). Both players need the same app version and the same LLVM version.";
    case IdentityMismatch::platform:
      return "The other player is on " + peer.platform + " and you are on " + local.platform +
             ". Online play needs the same platform for now.";
  }
  return "The other player's game does not match yours.";
}

}  // namespace mpt::asset_import
