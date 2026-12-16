#include "mpt/net/wire/packet.h"

#include "mpt/net/wire/byte_io.h"

namespace mpt::net::wire {

namespace {

constexpr std::uint32_t kStunMagicCookie = 0x2112A442;

std::uint8_t byteAt(std::span<const std::byte> d, std::size_t i) { return std::to_integer<std::uint8_t>(d[i]); }

bool bodySizeValid(PacketType type, std::size_t body) {
  switch (type) {
    case PacketType::hs_init: return body == kHsInitBody;
    case PacketType::hs_cookie: return body == kHsCookieBody;
    case PacketType::hs_resp: return body == kHsRespBody;
    case PacketType::punch: return body == kPunchBody;
    case PacketType::version_refused: return body == kVersionRefusedBody;
    case PacketType::data: return body >= kMinDataBody && body <= kMaxSealedBody;
  }
  return false;
}

}  // namespace

DatagramKind classifyDatagram(std::span<const std::byte> d) {
  if (d.size() >= 2 && byteAt(d, 0) == kMagic0 && byteAt(d, 1) == kMagic1) return DatagramKind::ours;
  // RFC 8489 §5: the top two bits are 0, the length is a multiple of 4 and matches, and the
  // magic cookie follows the type and length.
  if (d.size() >= 20 && (byteAt(d, 0) & 0xC0) == 0) {
    const std::uint32_t cookie = (static_cast<std::uint32_t>(byteAt(d, 4)) << 24) |
                                 (static_cast<std::uint32_t>(byteAt(d, 5)) << 16) |
                                 (static_cast<std::uint32_t>(byteAt(d, 6)) << 8) | byteAt(d, 7);
    const std::size_t length = (static_cast<std::size_t>(byteAt(d, 2)) << 8) | byteAt(d, 3);
    if (cookie == kStunMagicCookie && length % 4 == 0 && length + 20 == d.size()) return DatagramKind::stun;
  }
  return DatagramKind::junk;
}

std::optional<ParsedDatagram> parseDatagram(std::span<const std::byte> datagram) {
  if (datagram.size() < kOuterHeaderSize || datagram.size() > kMaxDatagram) return std::nullopt;
  if (classifyDatagram(datagram) != DatagramKind::ours) return std::nullopt;
  ByteReader r(datagram);
  r.u16();  // magic, checked above
  ParsedDatagram p;
  p.header.wire_version = r.u8();
  const std::uint8_t type = r.u8();
  if (type < static_cast<std::uint8_t>(PacketType::hs_init) ||
      type > static_cast<std::uint8_t>(PacketType::version_refused)) {
    return std::nullopt;
  }
  p.header.type = static_cast<PacketType>(type);
  p.header.conn_id = r.u32();
  p.header.seq = r.u64();
  if (!r.ok()) return std::nullopt;
  p.header_bytes = datagram.first(kOuterHeaderSize);
  p.body = datagram.subspan(kOuterHeaderSize);
  if (!bodySizeValid(p.header.type, p.body.size())) return std::nullopt;
  return p;
}

void writeOuterHeader(const OuterHeader& header, std::vector<std::byte>& out) {
  ByteWriter w(out, out.size() + kOuterHeaderSize);
  w.u8(kMagic0);
  w.u8(kMagic1);
  w.u8(header.wire_version);
  w.u8(static_cast<std::uint8_t>(header.type));
  w.u32(header.conn_id);
  w.u64(header.seq);
}

}  // namespace mpt::net::wire
