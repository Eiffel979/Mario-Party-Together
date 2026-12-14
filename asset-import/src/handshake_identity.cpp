#include "mpt/asset_import/handshake_identity.h"

#include <fstream>
#include <iterator>
#include <vector>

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

// Text from the wire goes into a message for the player: printable ASCII is kept, every other
// byte becomes "\xNN", and the result is capped at kMaxShownChars (ending in "..." when cut,
// never inside an escape). Defence in depth: netplay's parser validates fields first.
constexpr std::size_t kMaxShownChars = 64;

std::string shown(std::string_view text, std::size_t max_chars = kMaxShownChars) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::vector<std::string> pieces;  // one per input byte, so a cut never splits an escape
  std::size_t total = 0;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte >= 0x20 && byte < 0x7F) {
      pieces.emplace_back(1, c);
    } else {
      pieces.push_back(std::string("\\x") + kHex[byte >> 4] + kHex[byte & 0xF]);
    }
    total += pieces.back().size();
  }
  std::string out;
  if (total <= max_chars) {
    for (const std::string& piece : pieces) out += piece;
    return out;
  }
  for (const std::string& piece : pieces) {
    if (out.size() + piece.size() > max_chars - 3) break;
    out += piece;
  }
  return out + "...";
}

std::string short_hash(const std::string& sha256) { return shown(std::string_view(sha256).substr(0, 12)); }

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
  // The recipe ID names the title it builds ("mp4"). Anything else is not a title build.
  const std::optional<TitleId> recipe_title = parse_title_id(manifest.recipe);
  if (!recipe_title) {
    error = "The build manifest does not name a game build.";
    return std::nullopt;
  }
  if (*recipe_title != title) {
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
      return "Your game build (" + shown(local.build_id) +
             ") is a developer build from unpinned sources, and those never play online.";
    case IdentityMismatch::peer_unpinned:
      return "The other player's game build (" + shown(peer.build_id) +
             ") is a developer build from unpinned sources, and those never play online.";
    case IdentityMismatch::title:
      return "The other player is running " + std::string(to_string(peer.title)) + ", and you are running " +
             std::string(to_string(local.title)) + ".";
    case IdentityMismatch::dump:
      return "The other player's game dump (" + short_hash(peer.dump_sha256) + ") differs from yours (" +
             short_hash(local.dump_sha256) + "). Both players need the same region and revision.";
    case IdentityMismatch::build_id:
      return "The other player's game build (" + shown(peer.build_id) + ") differs from yours (" +
             shown(local.build_id) + "). Both players need the same app version and the same LLVM version.";
    case IdentityMismatch::platform:
      return "The other player is on " + shown(peer.platform) + " and you are on " + shown(local.platform) +
             ". Online play needs the same platform for now.";
  }
  return "The other player's game does not match yours.";
}

}  // namespace mpt::asset_import
