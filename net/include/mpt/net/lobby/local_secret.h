#pragma once

// The secret behind peer_tag (ADR 0015 §3.1, R15-12): 32 random bytes, made once per installation.
// It never leaves this PC and is never logged. What a host gets is the tag, which is the same each
// time this installation joins the same room and tells nothing across rooms.

#include <filesystem>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/lobby/messages.h"

namespace mpt::net::lobby {

// Wiped when it is destroyed, each copy by itself.
class LocalSecret {
 public:
  explicit LocalSecret(const crypto::Key32& bytes) : bytes_(bytes) {}
  LocalSecret(const LocalSecret&) = default;
  LocalSecret& operator=(const LocalSecret&) = default;
  ~LocalSecret() { crypto::wipe(bytes_.data(), bytes_.size()); }
  const crypto::Key32& bytes() const { return bytes_; }

 private:
  crypto::Key32 bytes_;
};

// BLAKE2b-128(key = secret, message = the host's static key).
PeerTag makePeerTag(const LocalSecret& secret, const crypto::Key32& host_key);

inline constexpr const char* kLocalSecretFile = "online_secret.bin";

struct LoadedSecret {
  LocalSecret secret;
  // False: the file could not be read or written, so this secret lasts until the app closes.
  bool stored = false;
};
// The secret in `folder`, which is made if it is missing. No file, or one that is damaged: a new
// secret, stored in its place. A file that is there but cannot be opened stays as it is.
LoadedSecret loadLocalSecret(const std::filesystem::path& folder);

}  // namespace mpt::net::lobby
