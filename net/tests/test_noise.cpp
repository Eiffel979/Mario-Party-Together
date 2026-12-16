#include <doctest/doctest.h>

#include <cstddef>
#include <new>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <fstream>
#include <nlohmann/json.hpp>

#include "mpt/net/crypto/noise.h"

using namespace mpt::net::crypto;

namespace {

std::vector<std::byte> fromHex(std::string_view hex) {
  std::vector<std::byte> out;
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<std::byte>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
  }
  return out;
}

template <std::size_t N>
std::array<std::uint8_t, N> arrayFromHex(std::string_view hex) {
  std::array<std::uint8_t, N> a{};
  const auto v = fromHex(hex);
  REQUIRE(v.size() == N);
  for (std::size_t i = 0; i < N; ++i) a[i] = std::to_integer<std::uint8_t>(v[i]);
  return a;
}

Key32 sequentialKey(int first) {
  Key32 k{};
  for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(first + static_cast<int>(i));
  return k;
}

std::vector<std::byte> bytesOf(std::string_view s) {
  const auto b = std::as_bytes(std::span(s.data(), s.size()));
  return {b.begin(), b.end()};
}

const std::vector<std::byte> kPrologue = bytesOf("MPT KAT prologue");

}  // namespace

TEST_CASE("libsodium starts") { REQUIRE(initialize()); }

// Known-answer vector from an independent reference: a Python implementation of the Noise
// rev. 34 NK pattern over the `cryptography` package and hashlib (not this code). Inputs: the
// responder's static private key is bytes 1..32, the initiator's ephemeral 33..64, the
// responder's ephemeral 65..96, prologue "MPT KAT prologue", payloads 01020304 and AABBCCDD.
// The published vector for this suite is replayed in the next test case.
TEST_CASE("Noise NK matches the known-answer vector") {
  REQUIRE(initialize());
  const KeyPair rs = keyPairFromPrivate(sequentialKey(1));
  CHECK(rs.public_key == arrayFromHex<32>("07a37cbc142093c8b755dc1b10e86cb426374ad16aa853ed0bdfc0b2b86d1c7c"));
  auto i = NoiseNK::initiator(rs.public_key, kPrologue, keyPairFromPrivate(sequentialKey(33)));
  auto r = NoiseNK::responder(rs, kPrologue, keyPairFromPrivate(sequentialKey(65)));

  std::vector<std::byte> m1, m2, p;
  REQUIRE(i.writeMessage(fromHex("01020304"), m1));
  CHECK(m1 == fromHex("5869aff450549732cbaaed5e5df9b30a6da31cb0e5742bad5ad4a1a768f1a67b"
                      "3bf260e352e8a6e9817844ba8fccefbf1f42bdb1"));
  REQUIRE(r.readMessage(m1, p));
  CHECK(p == fromHex("01020304"));
  REQUIRE(r.writeMessage(fromHex("aabbccdd"), m2));
  CHECK(m2 == fromHex("64b101b1d0be5a8704bd078f9895001fc03e8e9f9522f188dd128d9846d48466"
                      "7656671a0d4dbec071dfb028aa3bd993d92365cd"));
  p.clear();
  REQUIRE(i.readMessage(m2, p));
  CHECK(p == fromHex("aabbccdd"));
  REQUIRE(i.complete());
  REQUIRE(r.complete());

  const auto hash = arrayFromHex<64>(
      "1ac01d2374abf673c4bd5a3d815f4f2cb7a6eaad1114bb890e1f8fde552c950e"
      "282f9fb69d0f649a2d3e1da013d6a52eb951b8220e6237f134fe859edbff2665");
  CHECK(i.handshakeHash() == hash);
  CHECK(r.handshakeHash() == hash);
  const auto ik = i.split();
  const auto rk = r.split();
  CHECK(ik.send == arrayFromHex<32>("6594104c434a030141f249d100df4d1d3c7eb2e0ee6a7c53d9fbf2e43a108053"));
  CHECK(ik.recv == arrayFromHex<32>("e534c6b76636efd4e1e4d10dc08b700669962bee403b4de245ff493b10efe7ce"));
  CHECK(rk.send == ik.recv);
  CHECK(rk.recv == ik.send);

  std::vector<std::byte> ct;
  aeadEncrypt(ik.send, 7, bytesOf("ad"), bytesOf("transport i->r"), ct);
  CHECK(ct == fromHex("3efd1558e18b56aa5692d97632d173b4e2a78775e34c6794ff33ca24a803"));
}

// The published test vector for this suite from cacophony (the Noise test vectors), stored in
// tests/data/noise_nk_25519_chachapoly_blake2b.json with its source, commit and licence. The
// first two messages are the handshake; the rest are transport messages after Split, alternating
// initiator -> responder and back, each direction counting its nonce from 0, with empty AD.
TEST_CASE("Noise NK matches the published cacophony test vector") {
  REQUIRE(initialize());
  std::ifstream file(std::string(MPT_NET_TEST_DATA_DIR) + "/noise_nk_25519_chachapoly_blake2b.json");
  REQUIRE(file.good());
  const auto doc = nlohmann::json::parse(file);
  CHECK(doc.at("commit") == "8ee9d41e34a1a596cfa3ab12aa4069ff87dc1247");
  REQUIRE(doc.at("vectors").size() == 1);
  const auto& v = doc.at("vectors")[0];
  REQUIRE(v.at("protocol_name") == std::string(NoiseNK::kProtocolName));
  auto hex = [&](const char* key) { return fromHex(v.at(key).get<std::string>()); };
  auto key32 = [&](const char* key) { return arrayFromHex<32>(v.at(key).get<std::string>()); };

  const KeyPair resp_static = keyPairFromPrivate(key32("resp_static"));
  CHECK(resp_static.public_key == key32("init_remote_static"));
  auto i = NoiseNK::initiator(key32("init_remote_static"), hex("init_prologue"),
                              keyPairFromPrivate(key32("init_ephemeral")));
  auto r = NoiseNK::responder(resp_static, hex("resp_prologue"), keyPairFromPrivate(key32("resp_ephemeral")));

  const auto& messages = v.at("messages");
  REQUIRE(messages.size() >= 2);
  auto field = [&](std::size_t n, const char* key) { return fromHex(messages[n].at(key).get<std::string>()); };

  std::vector<std::byte> m1, m2, p;
  REQUIRE(i.writeMessage(field(0, "payload"), m1));
  CHECK(m1 == field(0, "ciphertext"));
  REQUIRE(r.readMessage(m1, p));
  CHECK(p == field(0, "payload"));
  REQUIRE(r.writeMessage(field(1, "payload"), m2));
  CHECK(m2 == field(1, "ciphertext"));
  p.clear();
  REQUIRE(i.readMessage(m2, p));
  CHECK(p == field(1, "payload"));
  REQUIRE(i.complete());
  CHECK(i.handshakeHash() == arrayFromHex<64>(v.at("handshake_hash").get<std::string>()));
  CHECK(r.handshakeHash() == i.handshakeHash());

  const auto ik = i.split();
  const auto rk = r.split();
  std::uint64_t n_i_to_r = 0, n_r_to_i = 0;
  for (std::size_t n = 2; n < messages.size(); ++n) {
    CAPTURE(n);
    const bool from_initiator = n % 2 == 0;
    const Key32& send_key = from_initiator ? ik.send : rk.send;
    const Key32& recv_key = from_initiator ? rk.recv : ik.recv;
    std::uint64_t& nonce = from_initiator ? n_i_to_r : n_r_to_i;
    std::vector<std::byte> ct, pt;
    aeadEncrypt(send_key, nonce, {}, field(n, "payload"), ct);
    CHECK(ct == field(n, "ciphertext"));
    REQUIRE(aeadDecrypt(recv_key, nonce, {}, ct, pt));
    CHECK(pt == field(n, "payload"));
    nonce++;
  }
}

TEST_CASE("HMAC-BLAKE2b matches the reference for an empty key and message") {
  CHECK(hmacBlake2b({}, {}) ==
        arrayFromHex<64>("198cd2006f66ff83fbbd913f78aca2251caf4f19fe9475aade8cf2091b99a684"
                         "66775177424f58286886cbae8229644cec747237d4b721735485e17372fdf59c"));
}

TEST_CASE("a handshake with random keys agrees on keys and carries payloads") {
  REQUIRE(initialize());
  const KeyPair host = generateKeyPair();
  auto i = NoiseNK::initiator(host.public_key, kPrologue);
  auto r = NoiseNK::responder(host, kPrologue);
  std::vector<std::byte> m1, m2, p;
  REQUIRE(i.writeMessage({}, m1));
  CHECK(m1.size() == NoiseNK::messageSize(0));
  REQUIRE(r.readMessage(m1, p));
  CHECK(p.empty());
  REQUIRE(r.writeMessage(bytesOf("hi"), m2));
  REQUIRE(i.readMessage(m2, p));
  CHECK(p == bytesOf("hi"));
  CHECK(i.split().send == r.split().recv);
  CHECK(i.split().recv == r.split().send);
  CHECK(i.split().send != i.split().recv);
}

TEST_CASE("the handshake fails for the wrong host key, prologue or a tampered message") {
  REQUIRE(initialize());
  const KeyPair host = generateKeyPair();
  const KeyPair impostor = generateKeyPair();
  std::vector<std::byte> m1, p;

  SUBCASE("the joiner expects another host's key") {
    auto i = NoiseNK::initiator(impostor.public_key, kPrologue);
    auto r = NoiseNK::responder(host, kPrologue);
    REQUIRE(i.writeMessage({}, m1));
    CHECK_FALSE(r.readMessage(m1, p));
  }
  SUBCASE("a different prologue (another wire version)") {
    auto i = NoiseNK::initiator(host.public_key, kPrologue);
    auto r = NoiseNK::responder(host, bytesOf("other prologue"));
    REQUIRE(i.writeMessage({}, m1));
    CHECK_FALSE(r.readMessage(m1, p));
  }
  SUBCASE("every single-bit flip of message 1 or 2 is caught") {
    auto i0 = NoiseNK::initiator(host.public_key, kPrologue);
    auto r0 = NoiseNK::responder(host, kPrologue);
    REQUIRE(i0.writeMessage(bytesOf("abcd"), m1));
    for (std::size_t bit = 0; bit < m1.size() * 8; ++bit) {
      auto r = r0;
      auto bad = m1;
      bad[bit / 8] ^= static_cast<std::byte>(1u << (bit % 8));
      p.clear();
      CHECK_FALSE(r.readMessage(bad, p));
      CHECK(p.empty());
    }
    REQUIRE(r0.readMessage(m1, p));
    std::vector<std::byte> m2;
    REQUIRE(r0.writeMessage(bytesOf("efgh"), m2));
    for (std::size_t bit = 0; bit < m2.size() * 8; ++bit) {
      auto i = i0;
      auto bad = m2;
      bad[bit / 8] ^= static_cast<std::byte>(1u << (bit % 8));
      std::vector<std::byte> q;
      CHECK_FALSE(i.readMessage(bad, q));
    }
    std::vector<std::byte> q;
    CHECK(i0.readMessage(m2, q));
  }
  SUBCASE("a low-order ephemeral key is refused") {
    auto r = NoiseNK::responder(host, kPrologue);
    std::vector<std::byte> zero_e(NoiseNK::messageSize(0), std::byte{0});  // e = 0: DH result is 0
    CHECK_FALSE(r.readMessage(zero_e, p));
  }
  SUBCASE("messages out of turn or too short are refused") {
    auto i = NoiseNK::initiator(host.public_key, kPrologue);
    auto r = NoiseNK::responder(host, kPrologue);
    CHECK_FALSE(r.writeMessage({}, m1));  // the responder speaks second
    CHECK_FALSE(i.readMessage(std::vector<std::byte>(48, std::byte{1}), p));
    REQUIRE(i.writeMessage({}, m1));
    CHECK_FALSE(i.writeMessage({}, m1));
    CHECK_FALSE(r.readMessage(std::span(m1).first(NoiseNK::messageSize(0) - 1), p));
  }
}

TEST_CASE("AEAD rejects a wrong nonce, key, associated data or a short ciphertext") {
  REQUIRE(initialize());
  const Key32 k = sequentialKey(9);
  std::vector<std::byte> ct, pt;
  aeadEncrypt(k, 5, bytesOf("hdr"), bytesOf("payload"), ct);
  CHECK(aeadDecrypt(k, 5, bytesOf("hdr"), ct, pt));
  CHECK(pt == bytesOf("payload"));
  pt.clear();
  CHECK_FALSE(aeadDecrypt(k, 6, bytesOf("hdr"), ct, pt));
  CHECK_FALSE(aeadDecrypt(sequentialKey(10), 5, bytesOf("hdr"), ct, pt));
  CHECK_FALSE(aeadDecrypt(k, 5, bytesOf("hdR"), ct, pt));
  CHECK_FALSE(aeadDecrypt(k, 5, bytesOf("hdr"), std::span(ct).first(15), pt));
  CHECK(pt.empty());
}

TEST_CASE("key pairs and transport keys wipe their secrets when destroyed (qa A4)") {
  REQUIRE(initialize());
  auto allZero = [](const std::byte* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
      if (p[i] != std::byte{0}) return false;
    }
    return true;
  };
  SUBCASE("KeyPair") {
    alignas(KeyPair) std::byte storage[sizeof(KeyPair)];
    auto* kp = new (storage) KeyPair(generateKeyPair());
    const auto offset = offsetof(KeyPair, private_key);
    REQUIRE_FALSE(allZero(storage + offset, 32));
    kp->~KeyPair();
    CHECK(allZero(storage + offset, 32));
  }
  SUBCASE("TransportKeys") {
    alignas(TransportKeys) std::byte storage[sizeof(TransportKeys)];
    auto* keys = new (storage) TransportKeys();
    keys->send = sequentialKey(1);
    keys->recv = sequentialKey(2);
    keys->~TransportKeys();
    CHECK(allZero(storage + offsetof(TransportKeys, send), 32));
    CHECK(allZero(storage + offsetof(TransportKeys, recv), 32));
  }
}
