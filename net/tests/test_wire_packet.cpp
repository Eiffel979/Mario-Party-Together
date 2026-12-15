#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "mpt/net/wire/byte_io.h"
#include "mpt/net/wire/packet.h"

using namespace mpt::net::wire;

namespace {

std::vector<std::byte> datagram(PacketType type, std::size_t body, std::uint8_t version = kWireVersion) {
  std::vector<std::byte> d;
  OuterHeader h;
  h.wire_version = version;
  h.type = type;
  h.conn_id = 0x11223344;
  h.seq = 0x0102030405060708ull;
  writeOuterHeader(h, d);
  d.resize(d.size() + body, std::byte{0x5A});
  return d;
}

std::vector<std::byte> bytes(std::initializer_list<int> v) {
  std::vector<std::byte> out;
  for (int b : v) out.push_back(static_cast<std::byte>(b));
  return out;
}

}  // namespace

TEST_CASE("ByteReader reads little-endian and fails sticky past the end") {
  const auto data = bytes({0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07});
  ByteReader r(data);
  CHECK(r.u16() == 0x0201);
  CHECK(r.u32() == 0x06050403);
  CHECK(r.ok());
  CHECK(r.u16() == 0);  // only one byte left
  CHECK_FALSE(r.ok());
  CHECK(r.u8() == 0);   // stays failed
  CHECK(r.bytes(0).empty());
  CHECK_FALSE(r.ok());
}

TEST_CASE("ByteWriter never writes past its limit") {
  std::vector<std::byte> out;
  ByteWriter w(out, 5);
  w.u32(0xAABBCCDD);
  CHECK(w.ok());
  w.u16(0x1122);  // would make 6
  CHECK_FALSE(w.ok());
  CHECK(out.size() == 4);
  CHECK(out == bytes({0xDD, 0xCC, 0xBB, 0xAA}));
}

TEST_CASE("outer header round-trips and marks the associated data") {
  auto d = datagram(PacketType::data, kMinDataBody);
  REQUIRE(d.size() == kOuterHeaderSize + kMinDataBody);
  CHECK(d[0] == std::byte{0x4D});
  CHECK(d[1] == std::byte{0x54});
  auto p = parseDatagram(d);
  REQUIRE(p);
  CHECK(p->header.wire_version == kWireVersion);
  CHECK(p->header.type == PacketType::data);
  CHECK(p->header.conn_id == 0x11223344u);
  CHECK(p->header.seq == 0x0102030405060708ull);
  CHECK(p->header_bytes.size() == kOuterHeaderSize);
  CHECK(p->header_bytes.data() == d.data());
  CHECK(p->body.size() == kMinDataBody);
}

TEST_CASE("sizes add up to the ADR's 1200-byte datagram") {
  CHECK(kOuterHeaderSize + kMaxBody + kTagSize == 1200);
  CHECK(kMaxBody == 1168);
  CHECK(kHsCookieBody <= kHsInitBody);  // no reply larger than its request
  CHECK(kHsRespBody <= kHsInitBody);
  CHECK(kVersionRefusedBody <= kHsInitBody);
}

TEST_CASE("parseDatagram enforces per-type body sizes") {
  CHECK(parseDatagram(datagram(PacketType::data, kMaxSealedBody)));
  CHECK_FALSE(parseDatagram(datagram(PacketType::data, kMaxSealedBody + 1)));
  CHECK_FALSE(parseDatagram(datagram(PacketType::data, kMinDataBody - 1)));
  CHECK(parseDatagram(datagram(PacketType::hs_init, kHsInitBody)));
  CHECK_FALSE(parseDatagram(datagram(PacketType::hs_init, kHsInitBody - 1)));
  CHECK_FALSE(parseDatagram(datagram(PacketType::hs_init, kHsInitBody + 1)));
  CHECK(parseDatagram(datagram(PacketType::hs_cookie, kHsCookieBody)));
  CHECK(parseDatagram(datagram(PacketType::hs_resp, kHsRespBody)));
  CHECK(parseDatagram(datagram(PacketType::punch, kPunchBody)));
  CHECK(parseDatagram(datagram(PacketType::version_refused, kVersionRefusedBody)));
  CHECK_FALSE(parseDatagram(datagram(PacketType::punch, kPunchBody + 4)));
}

TEST_CASE("parseDatagram rejects junk, unknown types and oversize datagrams") {
  CHECK_FALSE(parseDatagram({}));
  auto d = datagram(PacketType::data, kMinDataBody);
  CHECK_FALSE(parseDatagram(std::span(d).first(kOuterHeaderSize - 1)));
  auto bad_magic = d;
  bad_magic[1] = std::byte{0x55};
  CHECK_FALSE(parseDatagram(bad_magic));
  for (int t : {0, 7, 255}) {
    auto bad_type = d;
    bad_type[3] = static_cast<std::byte>(t);
    CHECK_FALSE(parseDatagram(bad_type));
  }
  std::vector<std::byte> huge(kMaxDatagram + 1, std::byte{0});
  huge[0] = std::byte{kMagic0};
  huge[1] = std::byte{kMagic1};
  CHECK_FALSE(parseDatagram(huge));
}

TEST_CASE("parseDatagram returns other wire versions for the caller to refuse") {
  auto p = parseDatagram(datagram(PacketType::hs_init, kHsInitBody, 9));
  REQUIRE(p);
  CHECK(p->header.wire_version == 9);
}

TEST_CASE("classifyDatagram tells ours, STUN and junk apart") {
  CHECK(classifyDatagram(datagram(PacketType::data, kMinDataBody)) == DatagramKind::ours);
  // A STUN Binding request: type 0x0001, length 0, magic cookie, 12-byte transaction id.
  auto stun = bytes({0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
  CHECK(classifyDatagram(stun) == DatagramKind::stun);
  auto stun_bad_len = stun;
  stun_bad_len[3] = std::byte{4};  // says 4 attribute bytes, has none
  CHECK(classifyDatagram(stun_bad_len) == DatagramKind::junk);
  auto stun_bad_cookie = stun;
  stun_bad_cookie[4] = std::byte{0x22};
  CHECK(classifyDatagram(stun_bad_cookie) == DatagramKind::junk);
  CHECK(classifyDatagram(bytes({0x4D})) == DatagramKind::junk);
  CHECK(classifyDatagram({}) == DatagramKind::junk);
}
