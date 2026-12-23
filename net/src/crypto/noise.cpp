#include "mpt/net/crypto/noise.h"

#include <sodium.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

namespace mpt::net::crypto {

namespace {

constexpr std::size_t kHashLen = 64;
constexpr std::size_t kBlockLen = 128;

const unsigned char* u(const std::byte* p) { return reinterpret_cast<const unsigned char*>(p); }
unsigned char* u(std::byte* p) { return reinterpret_cast<unsigned char*>(p); }

std::span<const std::uint8_t> asU8(std::span<const std::byte> s) {
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

std::array<std::uint8_t, 12> nonceFor(std::uint64_t n) {
  std::array<std::uint8_t, 12> nonce{};
  for (int i = 0; i < 8; ++i) nonce[4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(n >> (8 * i));
  return nonce;
}

Hash64 blake2b(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b = {}) {
  crypto_generichash_blake2b_state st;
  crypto_generichash_blake2b_init(&st, nullptr, 0, kHashLen);
  crypto_generichash_blake2b_update(&st, a.data(), a.size());
  crypto_generichash_blake2b_update(&st, b.data(), b.size());
  Hash64 out{};
  crypto_generichash_blake2b_final(&st, out.data(), out.size());
  return out;
}

}  // namespace

bool initialize() { return sodium_init() >= 0; }

void requireInitialized() {
  // Never run crypto without a working libsodium: no keys, no randomness, no handshakes.
  static std::atomic<bool> started{false};
  if (started.load(std::memory_order_acquire)) return;
  if (!initialize()) std::abort();
  started.store(true, std::memory_order_release);
}

void wipe(void* data, std::size_t size) { sodium_memzero(data, size); }

std::array<std::uint8_t, 32> sha256(std::span<const std::byte> data) {
  requireInitialized();
  std::array<std::uint8_t, 32> out{};
  crypto_hash_sha256(out.data(), reinterpret_cast<const unsigned char*>(data.data()), data.size());
  return out;
}

KeyPair generateKeyPair() {
  requireInitialized();  // a host makes its room key before listen() (#153)
  KeyPair kp;
  randombytes_buf(kp.private_key.data(), kp.private_key.size());
  crypto_scalarmult_base(kp.public_key.data(), kp.private_key.data());
  return kp;
}

KeyPair keyPairFromPrivate(const Key32& private_key) {
  KeyPair kp;
  kp.private_key = private_key;
  crypto_scalarmult_base(kp.public_key.data(), kp.private_key.data());
  return kp;
}

void aeadEncrypt(const Key32& key, std::uint64_t n, std::span<const std::byte> ad,
                 std::span<const std::byte> plaintext, std::vector<std::byte>& out) {
  const auto nonce = nonceFor(n);
  const std::size_t start = out.size();
  out.resize(start + plaintext.size() + crypto_aead_chacha20poly1305_ietf_ABYTES);
  unsigned long long written = 0;
  crypto_aead_chacha20poly1305_ietf_encrypt(u(out.data() + start), &written, u(plaintext.data()), plaintext.size(),
                                            u(ad.data()), ad.size(), nullptr, nonce.data(), key.data());
  out.resize(start + static_cast<std::size_t>(written));
}

bool aeadDecrypt(const Key32& key, std::uint64_t n, std::span<const std::byte> ad,
                 std::span<const std::byte> ciphertext, std::vector<std::byte>& out) {
  if (ciphertext.size() < crypto_aead_chacha20poly1305_ietf_ABYTES) return false;
  const auto nonce = nonceFor(n);
  const std::size_t start = out.size();
  out.resize(start + ciphertext.size() - crypto_aead_chacha20poly1305_ietf_ABYTES);
  unsigned long long written = 0;
  if (crypto_aead_chacha20poly1305_ietf_decrypt(u(out.data() + start), &written, nullptr, u(ciphertext.data()),
                                                ciphertext.size(), u(ad.data()), ad.size(), nonce.data(),
                                                key.data()) != 0) {
    out.resize(start);
    return false;
  }
  out.resize(start + static_cast<std::size_t>(written));
  return true;
}

void randomBytes(std::span<std::uint8_t> out) {
  requireInitialized();
  randombytes_buf(out.data(), out.size());
}

std::array<std::uint8_t, 16> keyedHash16(const Key32& key, std::span<const std::uint8_t> data) {
  std::array<std::uint8_t, 16> out{};
  crypto_generichash_blake2b(out.data(), out.size(), data.data(), data.size(), key.data(), key.size());
  return out;
}

bool equalConstantTime(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
  return a.size() == b.size() && sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

KeyPair::~KeyPair() { wipe(private_key.data(), private_key.size()); }

void TransportKeys::wipeKeys() {
  wipe(send.data(), send.size());
  wipe(recv.data(), recv.size());
}

Hash64 hmacBlake2b(std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) {
  // RFC 2104 with BLAKE2b-512 (BLOCKLEN 128). Noise keys here are at most HASHLEN bytes.
  std::array<std::uint8_t, kBlockLen> k{};
  if (key.size() > kBlockLen) {
    const Hash64 hk = blake2b(key);
    std::copy(hk.begin(), hk.end(), k.begin());
  } else {
    std::copy(key.begin(), key.end(), k.begin());
  }
  std::array<std::uint8_t, kBlockLen> ipad{}, opad{};
  for (std::size_t i = 0; i < kBlockLen; ++i) {
    ipad[i] = static_cast<std::uint8_t>(k[i] ^ 0x36);
    opad[i] = static_cast<std::uint8_t>(k[i] ^ 0x5C);
  }
  const Hash64 inner = blake2b(ipad, data);
  const Hash64 out = blake2b(opad, inner);
  wipe(k.data(), k.size());
  wipe(ipad.data(), ipad.size());
  wipe(opad.data(), opad.size());
  return out;
}

void noiseHkdf(const Hash64& chaining_key, std::span<const std::uint8_t> ikm, Hash64& out1, Hash64& out2) {
  Hash64 temp = hmacBlake2b(chaining_key, ikm);
  const std::uint8_t one = 0x01;
  out1 = hmacBlake2b(temp, std::span(&one, 1));
  std::array<std::uint8_t, kHashLen + 1> second{};
  std::copy(out1.begin(), out1.end(), second.begin());
  second[kHashLen] = 0x02;
  out2 = hmacBlake2b(temp, second);
  wipe(temp.data(), temp.size());
  wipe(second.data(), second.size());
}

NoiseNK::~NoiseNK() {
  wipe(ck_.data(), ck_.size());
  wipe(k_.data(), k_.size());
  // s_, e_ and fixed_e_ wipe their private keys themselves (KeyPair).
}

void NoiseNK::initializeSymmetric(std::span<const std::byte> prologue) {
  // The protocol name is shorter than HASHLEN, so h is the name padded with zeros.
  h_.fill(0);
  std::memcpy(h_.data(), kProtocolName.data(), kProtocolName.size());
  ck_ = h_;
  has_k_ = false;
  n_ = 0;
  mixHash(asU8(prologue));
}

void NoiseNK::mixHash(std::span<const std::uint8_t> data) { h_ = blake2b(h_, data); }

bool NoiseNK::mixKeyDh(const Key32& private_key, const Key32& public_key) {
  Key32 shared{};
  // libsodium refuses an all-zero result (a low-order public key): the handshake fails.
  if (crypto_scalarmult(shared.data(), private_key.data(), public_key.data()) != 0) return false;
  Hash64 out1{}, out2{};
  noiseHkdf(ck_, shared, out1, out2);
  ck_ = out1;
  std::copy_n(out2.begin(), k_.size(), k_.begin());
  has_k_ = true;
  n_ = 0;
  wipe(shared.data(), shared.size());
  wipe(out1.data(), out1.size());
  wipe(out2.data(), out2.size());
  return true;
}

void NoiseNK::encryptAndHash(std::span<const std::byte> plaintext, std::vector<std::byte>& out) {
  const std::size_t start = out.size();
  if (has_k_) {
    aeadEncrypt(k_, n_++, std::as_bytes(std::span(h_)), plaintext, out);
  } else {
    out.insert(out.end(), plaintext.begin(), plaintext.end());
  }
  mixHash(asU8(std::span(out).subspan(start)));
}

bool NoiseNK::decryptAndHash(std::span<const std::byte> ciphertext, std::vector<std::byte>& out) {
  if (has_k_) {
    if (!aeadDecrypt(k_, n_++, std::as_bytes(std::span(h_)), ciphertext, out)) return false;
  } else {
    out.insert(out.end(), ciphertext.begin(), ciphertext.end());
  }
  mixHash(asU8(ciphertext));
  return true;
}

NoiseNK NoiseNK::initiator(const Key32& responder_static_public, std::span<const std::byte> prologue,
                           std::optional<KeyPair> ephemeral) {
  NoiseNK hs;
  hs.initiator_ = true;
  hs.rs_ = responder_static_public;
  hs.fixed_e_ = ephemeral;
  hs.initializeSymmetric(prologue);
  hs.mixHash(hs.rs_);  // pre-message: <- s
  return hs;
}

NoiseNK NoiseNK::responder(const KeyPair& static_keys, std::span<const std::byte> prologue,
                           std::optional<KeyPair> ephemeral) {
  NoiseNK hs;
  hs.initiator_ = false;
  hs.s_ = static_keys;
  hs.fixed_e_ = ephemeral;
  hs.initializeSymmetric(prologue);
  hs.mixHash(hs.s_.public_key);  // pre-message: <- s
  return hs;
}

bool NoiseNK::writeMessage(std::span<const std::byte> payload, std::vector<std::byte>& out) {
  const bool my_turn = initiator_ ? step_ == 0 : step_ == 1;
  if (!my_turn) return false;
  e_ = fixed_e_ ? *fixed_e_ : generateKeyPair();
  const std::size_t start = out.size();
  const auto e_bytes = std::as_bytes(std::span(e_.public_key));
  out.insert(out.end(), e_bytes.begin(), e_bytes.end());
  mixHash(e_.public_key);
  // -> e, es (initiator)   <- e, ee (responder)
  const bool dh_ok = initiator_ ? mixKeyDh(e_.private_key, rs_) : mixKeyDh(e_.private_key, re_);
  if (!dh_ok) {
    out.resize(start);
    return false;
  }
  encryptAndHash(payload, out);
  step_++;
  return true;
}

bool NoiseNK::readMessage(std::span<const std::byte> message, std::vector<std::byte>& payload_out) {
  const bool my_turn = initiator_ ? step_ == 1 : step_ == 0;
  if (!my_turn || message.size() < kDhLen + kTagLen) return false;
  std::memcpy(re_.data(), message.data(), kDhLen);
  mixHash(re_);
  // -> e, es (read by the responder: DH(s, re))   <- e, ee (read by the initiator: DH(e, re))
  const bool dh_ok = initiator_ ? mixKeyDh(e_.private_key, re_) : mixKeyDh(s_.private_key, re_);
  if (!dh_ok) return false;
  const std::size_t start = payload_out.size();
  if (!decryptAndHash(message.subspan(kDhLen), payload_out)) {
    payload_out.resize(start);
    return false;
  }
  step_++;
  return true;
}

TransportKeys NoiseNK::split() const {
  TransportKeys keys;
  if (!complete()) return keys;
  Hash64 t1{}, t2{};
  noiseHkdf(ck_, {}, t1, t2);
  Key32 k1{}, k2{};
  std::copy_n(t1.begin(), k1.size(), k1.begin());
  std::copy_n(t2.begin(), k2.size(), k2.begin());
  // The first key encrypts initiator -> responder.
  keys.send = initiator_ ? k1 : k2;
  keys.recv = initiator_ ? k2 : k1;
  keys.handshake_hash = h_;
  wipe(t1.data(), t1.size());
  wipe(t2.data(), t2.size());
  wipe(k1.data(), k1.size());
  wipe(k2.data(), k2.size());
  return keys;
}

}  // namespace mpt::net::crypto
