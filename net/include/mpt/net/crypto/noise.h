#pragma once

// Noise NK handshake and transport keys (ADR 0015 §1.2): Noise_NK_25519_ChaChaPoly_BLAKE2b,
// Noise protocol framework revision 34, built from libsodium's X25519, ChaCha20-Poly1305 (IETF)
// and BLAKE2b. HMAC and HKDF follow the Noise spec §4.3 (HMAC-BLAKE2b, not keyed BLAKE2b).
//
//   NK:
//     <- s
//     ...
//     -> e, es
//     <- e, ee
//
// The joiner (initiator) knows the host's static key in advance; the host is authenticated, the
// joiner is anonymous at this layer.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace mpt::net::crypto {

using Key32 = std::array<std::uint8_t, 32>;
using Hash64 = std::array<std::uint8_t, 64>;

// Starts libsodium. Safe to call more than once and from several threads. Returns false only if
// libsodium cannot start; nothing in this header may be used then.
//
// The application calls this once at startup, before any online screen, and shows an error
// (online play unavailable) if it returns false. requireInitialized() below stays as the
// backstop: it aborts rather than run crypto without libsodium (#153).
bool initialize();
// initialize(), and abort if libsodium cannot start. Called by every entry point that uses
// crypto (Endpoint::listen and connect, the handshake classes, generateKeyPair, randomBytes), so
// a caller cannot forget it (qa A5, #153). Cheap once libsodium has started.
void requireInitialized();

// Every copy wipes its private key when it is destroyed (qa A4).
struct KeyPair {
  Key32 public_key{};
  Key32 private_key{};
  ~KeyPair();
};

KeyPair generateKeyPair();
// The key pair for a given private key. For tests and known-answer vectors only.
KeyPair keyPairFromPrivate(const Key32& private_key);

// SHA-256 (ADR 0014 rule 10: the transfer header's integrity check).
std::array<std::uint8_t, 32> sha256(std::span<const std::byte> data);

// Overwrites memory in a way the compiler cannot remove.
void wipe(void* data, std::size_t size);

// ChaCha20-Poly1305 (IETF) with the Noise nonce layout: 32 zero bits, then n little-endian.
// encrypt appends ciphertext and tag; decrypt appends plaintext and returns false (appending
// nothing) if the tag does not verify.
void aeadEncrypt(const Key32& key, std::uint64_t n, std::span<const std::byte> ad,
                 std::span<const std::byte> plaintext, std::vector<std::byte>& out);
bool aeadDecrypt(const Key32& key, std::uint64_t n, std::span<const std::byte> ad,
                 std::span<const std::byte> ciphertext, std::vector<std::byte>& out);

// Keys for the session after the handshake. `send` encrypts what this side sends. Every copy
// wipes its keys when it is destroyed (qa A4).
struct TransportKeys {
  Key32 send{};
  Key32 recv{};
  Hash64 handshake_hash{};
  void wipeKeys();
  ~TransportKeys() { wipeKeys(); }
};

class NoiseNK {
 public:
  static constexpr std::string_view kProtocolName = "Noise_NK_25519_ChaChaPoly_BLAKE2b";
  static constexpr std::size_t kDhLen = 32;
  static constexpr std::size_t kTagLen = 16;

  // `ephemeral` fixes the ephemeral key, for known-answer tests only; normally it is generated.
  static NoiseNK initiator(const Key32& responder_static_public, std::span<const std::byte> prologue,
                           std::optional<KeyPair> ephemeral = std::nullopt);
  static NoiseNK responder(const KeyPair& static_keys, std::span<const std::byte> prologue,
                           std::optional<KeyPair> ephemeral = std::nullopt);

  NoiseNK(const NoiseNK&) = default;
  NoiseNK& operator=(const NoiseNK&) = default;
  ~NoiseNK();

  // The initiator writes message 1, the responder message 2. Appends e, then the encrypted
  // payload. Returns false if it is not this side's turn or a DH result is invalid.
  bool writeMessage(std::span<const std::byte> payload, std::vector<std::byte>& out);
  // The responder reads message 1, the initiator message 2. Appends the payload. Returns false
  // on any failure; the state is then unusable (copy it first to retry with another message).
  bool readMessage(std::span<const std::byte> message, std::vector<std::byte>& payload_out);

  bool complete() const { return step_ == 2; }
  // Valid once complete().
  TransportKeys split() const;
  const Hash64& handshakeHash() const { return h_; }
  const Key32& localEphemeralPublic() const { return e_.public_key; }

  // Wire size of a handshake message with this payload size.
  static constexpr std::size_t messageSize(std::size_t payload) { return kDhLen + payload + kTagLen; }

 private:
  NoiseNK() = default;
  void initializeSymmetric(std::span<const std::byte> prologue);
  void mixHash(std::span<const std::uint8_t> data);
  bool mixKeyDh(const Key32& private_key, const Key32& public_key);
  void encryptAndHash(std::span<const std::byte> plaintext, std::vector<std::byte>& out);
  bool decryptAndHash(std::span<const std::byte> ciphertext, std::vector<std::byte>& out);

  bool initiator_ = false;
  int step_ = 0;  // messages processed so far
  Hash64 h_{};
  Hash64 ck_{};
  Key32 k_{};
  bool has_k_ = false;
  std::uint64_t n_ = 0;
  KeyPair s_{};   // responder only
  KeyPair e_{};
  Key32 rs_{};    // initiator only
  Key32 re_{};
  std::optional<KeyPair> fixed_e_;
};

// Other primitives the transport needs.
void randomBytes(std::span<std::uint8_t> out);
// BLAKE2b with a 32-byte key and a 16-byte output (handshake cookies, ADR 0015 §1.2).
std::array<std::uint8_t, 16> keyedHash16(const Key32& key, std::span<const std::uint8_t> data);
// Compares in time independent of where the inputs differ. Different sizes compare unequal.
bool equalConstantTime(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b);

// HMAC-BLAKE2b and the Noise HKDF, exposed for tests.
Hash64 hmacBlake2b(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data);
void noiseHkdf(const Hash64& chaining_key, std::span<const std::uint8_t> ikm, Hash64& out1, Hash64& out2);

}  // namespace mpt::net::crypto
