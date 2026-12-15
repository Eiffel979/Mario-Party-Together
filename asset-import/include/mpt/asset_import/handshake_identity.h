#pragma once

// What a peer's build looks like to a netplay handshake (Phase 2 work item P2-20, phase 2
// plan §3.2, ADR 0009 Consequences).
//
// Before seats are assigned, the host checks that every peer has the same title and dump,
// the same game module build_id (which covers pins, patches, recipe and toolchain) and the
// same platform, and that no build is unpinned. asset-import knows all of these from the
// verified dump and its build manifest; this header hands them to netplay as one small
// value, so netplay never reads cache folders or manifests itself.
//
// Only hashes and identifiers cross the network, never files (ADR 0001): the identity holds
// no path, no user name and nothing from the dump but its SHA-256.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/dump.h"
#include "mpt/core/title_id.h"

namespace mpt::asset_import {

struct BuildManifest;

struct HandshakeIdentity {
  TitleId title{};
  std::string dump_sha256;  // 64 lowercase hex characters, the normalized dump
  std::string build_id;     // the build manifest's runtime_build_version, e.g. "mp4-0123456789abcdef"
  std::string platform;     // the running host, see current_platform()
  bool unpinned = false;    // an unpinned build never joins (ADR 0009 §1)

  bool operator==(const HandshakeIdentity&) const = default;
};

// The platform this process was built for, as "<os>-<arch>": "windows-x86_64",
// "linux-x86_64", "windows-arm64", ... Unknown parts are "unknown". Peers must match
// until E3c (decision D-2): a Linux peer is refused even with the same build_id.
std::string_view current_platform();

// The identity of a verified dump's build, read from the manifest in its build_dir.
// Fails, with `error` set, if the dump has no build folder, the manifest is missing or
// malformed, or the manifest is not a build of this dump or of this title (its recipe ID
// must name a TitleId). An unpinned build is returned (with `unpinned` set) so the caller
// can say why it cannot join.
std::optional<HandshakeIdentity> handshake_identity(const VerifiedDump& dump, std::string& error);

// The same from a manifest already in memory (for example BuildOutcome::manifest).
std::optional<HandshakeIdentity> handshake_identity(TitleId title, const BuildManifest& manifest,
                                                    std::string& error);

// Why two identities cannot play together, in the order the handshake reports them.
enum class IdentityMismatch {
  local_unpinned,  // this machine's build is unpinned
  peer_unpinned,   // the other machine's build is unpinned
  title,
  dump,
  build_id,
  platform,
};

// Every mismatch between this machine's identity and a peer's; empty means they may join.
std::vector<IdentityMismatch> compare_identities(const HandshakeIdentity& local, const HandshakeIdentity& peer);

// A message for the player that names the mismatch, e.g. "The other player's game build
// (mp4-1111111111111111) differs from yours (mp4-2222222222222222). Both players need the
// same app version and the same LLVM version." Dump hashes are shortened to 12 characters.
// Text from either identity is shown safely: bytes outside printable ASCII become "\xNN",
// and each field is capped at 64 characters (ending in "..." when cut).
std::string describe_mismatch(IdentityMismatch mismatch, const HandshakeIdentity& local,
                              const HandshakeIdentity& peer);

}  // namespace mpt::asset_import
