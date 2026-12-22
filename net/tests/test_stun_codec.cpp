#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "mpt/net/wire/stun.h"

using namespace mpt::net;
using namespace mpt::net::wire::stun;

namespace {

std::vector<std::byte> bytes(std::initializer_list<unsigned> v) {
  std::vector<std::byte> out;
  for (unsigned b : v) out.push_back(static_cast<std::byte>(b));
  return out;
}

// Builds STUN messages independently of the codec's encoder: header, then attributes padded
// to 4 bytes, the length fixed up at the end. fingerprint() appends a FINGERPRINT over what is
// there so far.
struct Msg {
  std::vector<std::byte> d;
  explicit Msg(std::uint16_t type, const TransactionId& id, std::uint32_t cookie = kMagicCookie) {
    put16(type);
    put16(0);
    put16(static_cast<std::uint16_t>(cookie >> 16));
    put16(static_cast<std::uint16_t>(cookie & 0xFFFF));
    for (auto b : id) d.push_back(std::byte{b});
  }
  void put16(std::uint16_t v) {
    d.push_back(static_cast<std::byte>(v >> 8));
    d.push_back(static_cast<std::byte>(v & 0xFF));
  }
  void fixLength() {
    const auto len = static_cast<std::uint16_t>(d.size() - kHeaderSize);
    d[2] = static_cast<std::byte>(len >> 8);
    d[3] = static_cast<std::byte>(len & 0xFF);
  }
  Msg& attr(std::uint16_t type, const std::vector<std::byte>& value) {
    put16(type);
    put16(static_cast<std::uint16_t>(value.size()));
    d.insert(d.end(), value.begin(), value.end());
    while (d.size() % 4 != 0) d.push_back(std::byte{0});
    fixLength();
    return *this;
  }
  Msg& fingerprint() {
    put16(attr::kFingerprint);
    put16(4);
    fixLength();  // the length covers the FINGERPRINT before the CRC is taken
    d[2] = static_cast<std::byte>((d.size() + 4 - kHeaderSize) >> 8);
    d[3] = static_cast<std::byte>((d.size() + 4 - kHeaderSize) & 0xFF);
    const std::uint32_t crc = crc32(std::span(d).first(d.size() - 4)) ^ 0x5354554Eu;
    put16(static_cast<std::uint16_t>(crc >> 16));
    put16(static_cast<std::uint16_t>(crc & 0xFFFF));
    return *this;
  }
};

const TransactionId kId{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};

// XOR-MAPPED-ADDRESS value for an IPv4 address and port.
std::vector<std::byte> xorV4(std::array<std::uint8_t, 4> ip, std::uint16_t port) {
  const std::uint16_t xp = static_cast<std::uint16_t>(port ^ 0x2112);
  return bytes({0, 1, static_cast<unsigned>(xp >> 8), static_cast<unsigned>(xp & 0xFF), ip[0] ^ 0x21u, ip[1] ^ 0x12u,
                ip[2] ^ 0xA4u, ip[3] ^ 0x42u});
}

}  // namespace

TEST_CASE("CRC-32 matches the standard check value") {
  const auto d = bytes({'1', '2', '3', '4', '5', '6', '7', '8', '9'});
  CHECK(crc32(d) == 0xCBF43926u);
}

// RFC 5769 §2.2, "Sample IPv4 Response": SOFTWARE "test vector", XOR-MAPPED-ADDRESS
// 192.0.2.1:32853, MESSAGE-INTEGRITY, FINGERPRINT. Transcribed from the RFC; its FINGERPRINT
// checking out confirms both the transcription and our CRC-32.
TEST_CASE("the RFC 5769 sample IPv4 response parses, and a flipped bit fails its fingerprint") {
  const auto v = bytes({0x01, 0x01, 0x00, 0x3c, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6,
                        0x86, 0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x20, 0x76,
                        0x65, 0x63, 0x74, 0x6f, 0x72, 0x20, 0x00, 0x20, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1,
                        0x12, 0xa6, 0x43, 0x00, 0x08, 0x00, 0x14, 0x2b, 0x91, 0xf5, 0x99, 0xfd, 0x9e, 0x90, 0xc3,
                        0x8c, 0x74, 0x89, 0xf9, 0x2a, 0xf9, 0xba, 0x53, 0xf0, 0x6b, 0xe7, 0xd7, 0x80, 0x28, 0x00,
                        0x04, 0xc0, 0x7d, 0x4c, 0x96});
  const auto r = parseBindingResponse(v);
  REQUIRE(r);
  CHECK(r->success);
  CHECK(r->id == TransactionId{0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86, 0xfa, 0x87, 0xdf, 0xae});
  REQUIRE(r->mapped);
  CHECK(r->mapped->family == NetAddress::Family::ipv4);
  CHECK(r->mapped->ip[0] == 192);
  CHECK(r->mapped->ip[1] == 0);
  CHECK(r->mapped->ip[2] == 2);
  CHECK(r->mapped->ip[3] == 1);
  CHECK(r->mapped->port == 32853);

  for (std::size_t i : {std::size_t{1}, std::size_t{30}, std::size_t{45}, v.size() - 1}) {
    auto bad = v;
    bad[i] ^= std::byte{0x01};
    CHECK_FALSE(parseBindingResponse(bad));
  }
}

TEST_CASE("a Binding request is the bare 20-byte header") {
  const auto req = encodeBindingRequest(kId);
  REQUIRE(req.size() == kHeaderSize);
  CHECK(req[0] == std::byte{0x00});
  CHECK(req[1] == std::byte{0x01});
  CHECK(req[2] == std::byte{0x00});
  CHECK(req[3] == std::byte{0x00});
  CHECK(req[4] == std::byte{0x21});
  CHECK(req[7] == std::byte{0x42});
  CHECK(transactionIdOf(req) == kId);
  CHECK_FALSE(parseBindingResponse(req));  // a request is not a response
}

TEST_CASE("XOR-MAPPED-ADDRESS decodes for IPv4 and IPv6, and wins over MAPPED-ADDRESS") {
  SUBCASE("IPv4") {
    const auto r = parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, xorV4({203, 0, 113, 7}, 40001)).d);
    REQUIRE(r);
    REQUIRE(r->mapped);
    CHECK(r->mapped->ip[0] == 203);
    CHECK(r->mapped->ip[3] == 7);
    CHECK(r->mapped->port == 40001);
  }
  SUBCASE("IPv6: the address is XORed with the cookie and the transaction ID") {
    const std::array<std::uint8_t, 16> ip{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x12, 0x34};
    std::array<std::uint8_t, 16> key{0x21, 0x12, 0xA4, 0x42};
    for (std::size_t i = 0; i < 12; ++i) key[4 + i] = kId[i];
    std::vector<std::byte> v = bytes({0, 2, 0x80 ^ 0x21, 0x55 ^ 0x12});
    for (std::size_t i = 0; i < 16; ++i) v.push_back(static_cast<std::byte>(ip[i] ^ key[i]));
    const auto r = parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, v).fingerprint().d);
    REQUIRE(r);
    REQUIRE(r->mapped);
    CHECK(r->mapped->family == NetAddress::Family::ipv6);
    CHECK(r->mapped->ip == ip);
    CHECK(r->mapped->port == 0x8055);
  }
  SUBCASE("MAPPED-ADDRESS only (old servers), and XOR first when both are there") {
    const auto plain = bytes({0, 1, 0x9C, 0x41, 198, 51, 100, 9});  // 198.51.100.9:40001
    auto r = parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kMappedAddress, plain).d);
    REQUIRE(r);
    REQUIRE(r->mapped);
    CHECK(r->mapped->ip[0] == 198);
    r = parseBindingResponse(Msg(kBindingSuccess, kId)
                                 .attr(attr::kMappedAddress, plain)
                                 .attr(attr::kXorMappedAddress, xorV4({203, 0, 113, 7}, 40001))
                                 .d);
    REQUIRE(r);
    CHECK(r->mapped->ip[0] == 203);
  }
  SUBCASE("only the first of a repeated attribute counts") {
    const auto r = parseBindingResponse(Msg(kBindingSuccess, kId)
                                            .attr(attr::kXorMappedAddress, xorV4({203, 0, 113, 7}, 1))
                                            .attr(attr::kXorMappedAddress, xorV4({203, 0, 113, 8}, 2))
                                            .d);
    REQUIRE(r);
    CHECK(r->mapped->port == 1);
  }
}

TEST_CASE("error responses carry their code") {
  const auto r = parseBindingResponse(Msg(kBindingError, kId).attr(attr::kErrorCode, bytes({0, 0, 4, 20, 'x', 'y'})).d);
  REQUIRE(r);
  CHECK_FALSE(r->success);
  CHECK(r->error_code == 420);
  CHECK_FALSE(r->mapped);
  CHECK_FALSE(parseBindingResponse(Msg(kBindingError, kId).attr(attr::kErrorCode, bytes({0, 0, 7, 0})).d));  // class 7
  CHECK_FALSE(parseBindingResponse(Msg(kBindingError, kId).attr(attr::kErrorCode, bytes({0, 0, 4, 100})).d));
}

TEST_CASE("malformed and unacceptable responses are refused") {
  const auto good_attr = xorV4({203, 0, 113, 7}, 40001);
  REQUIRE(parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, good_attr).d));

  CHECK_FALSE(parseBindingResponse(Msg(kBindingSuccess, kId, 0x2112A443).attr(attr::kXorMappedAddress, good_attr).d));
  CHECK_FALSE(parseBindingResponse(Msg(0x0102, kId).attr(attr::kXorMappedAddress, good_attr).d));  // not Binding
  CHECK_FALSE(parseBindingResponse(Msg(0x4101, kId).d));                                          // top bits set

  auto truncated = Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, good_attr).d;
  truncated.pop_back();
  CHECK_FALSE(parseBindingResponse(truncated));  // length no longer matches

  auto overrun = Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, good_attr).d;
  overrun[kHeaderSize + 3] = std::byte{12};  // the attribute claims more than the message holds
  CHECK_FALSE(parseBindingResponse(overrun));

  // Unknown comprehension-required attributes refuse the response; optional ones are skipped.
  CHECK_FALSE(parseBindingResponse(Msg(kBindingSuccess, kId).attr(0x7FFF, bytes({1, 2, 3, 4})).attr(attr::kXorMappedAddress, good_attr).d));
  CHECK(parseBindingResponse(Msg(kBindingSuccess, kId).attr(0xC001, bytes({1, 2, 3})).attr(attr::kXorMappedAddress, good_attr).d));

  // Address family and size must agree.
  auto bad_family = good_attr;
  bad_family[1] = std::byte{3};
  CHECK_FALSE(parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, bad_family).d));
  auto v4_too_long = good_attr;
  v4_too_long.resize(20);
  CHECK_FALSE(parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, v4_too_long).d));

  // FINGERPRINT must be last.
  auto fp_not_last = Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, good_attr).fingerprint();
  fp_not_last.attr(0xC001, bytes({1, 2, 3, 4}));
  CHECK_FALSE(parseBindingResponse(fp_not_last.d));
  CHECK(parseBindingResponse(Msg(kBindingSuccess, kId).attr(attr::kXorMappedAddress, good_attr).fingerprint().d));

  // After MESSAGE-INTEGRITY everything but FINGERPRINT is ignored, even what would be refused.
  const auto r = parseBindingResponse(Msg(kBindingSuccess, kId)
                                          .attr(attr::kXorMappedAddress, good_attr)
                                          .attr(attr::kMessageIntegrity, std::vector<std::byte>(20))
                                          .attr(0x7FFF, bytes({1}))
                                          .attr(attr::kXorMappedAddress, bad_family)
                                          .fingerprint()
                                          .d);
  REQUIRE(r);
  CHECK(r->mapped->port == 40001);

  CHECK_FALSE(transactionIdOf(std::vector<std::byte>(19)));
}
