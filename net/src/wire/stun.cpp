#include "mpt/net/wire/stun.h"

namespace mpt::net::wire::stun {

namespace {

constexpr std::uint32_t kFingerprintXor = 0x5354554E;  // "STUN", RFC 8489 §14.7

std::uint8_t at(std::span<const std::byte> d, std::size_t i) { return std::to_integer<std::uint8_t>(d[i]); }
std::uint16_t be16(std::span<const std::byte> d, std::size_t i) {
  return static_cast<std::uint16_t>((at(d, i) << 8) | at(d, i + 1));
}
std::uint32_t be32(std::span<const std::byte> d, std::size_t i) {
  return (static_cast<std::uint32_t>(be16(d, i)) << 16) | be16(d, i + 2);
}

void put16(std::vector<std::byte>& out, std::uint16_t v) {
  out.push_back(static_cast<std::byte>(v >> 8));
  out.push_back(static_cast<std::byte>(v & 0xFF));
}
void put32(std::vector<std::byte>& out, std::uint32_t v) {
  put16(out, static_cast<std::uint16_t>(v >> 16));
  put16(out, static_cast<std::uint16_t>(v & 0xFFFF));
}

bool headerOk(std::span<const std::byte> d) {
  if (d.size() < kHeaderSize || (at(d, 0) & 0xC0) != 0) return false;
  const std::size_t length = be16(d, 2);
  return length % 4 == 0 && length + kHeaderSize == d.size() && be32(d, 4) == kMagicCookie;
}

// Known comprehension-required attributes a response may carry and we may ignore.
bool knownRequired(std::uint16_t type) {
  switch (type) {
    case attr::kMappedAddress:
    case attr::kUsername:
    case attr::kMessageIntegrity:
    case attr::kErrorCode:
    case attr::kUnknownAttributes:
    case attr::kRealm:
    case attr::kNonce:
    case attr::kMessageIntegritySha256:
    case attr::kPasswordAlgorithm:
    case attr::kUserhash:
    case attr::kXorMappedAddress:
      return true;
    default:
      return false;
  }
}

// MAPPED-ADDRESS or XOR-MAPPED-ADDRESS (RFC 8489 §14.1, §14.2). nullopt if malformed.
std::optional<NetAddress> readAddress(std::span<const std::byte> v, bool xored, const TransactionId& id) {
  if (v.size() < 4) return std::nullopt;
  const std::uint8_t family = at(v, 1);
  std::uint16_t port = be16(v, 2);
  NetAddress a;
  std::size_t len = 0;
  if (family == 0x01 && v.size() == 8) {
    a.family = NetAddress::Family::ipv4;
    len = 4;
  } else if (family == 0x02 && v.size() == 20) {
    a.family = NetAddress::Family::ipv6;
    len = 16;
  } else {
    return std::nullopt;
  }
  // The XOR key: the magic cookie, then the transaction ID (IPv6 only).
  std::array<std::uint8_t, 16> key{};
  for (std::size_t i = 0; i < 4; ++i) key[i] = static_cast<std::uint8_t>(kMagicCookie >> (24 - 8 * i));
  for (std::size_t i = 0; i < 12; ++i) key[4 + i] = id[i];
  if (xored) port = static_cast<std::uint16_t>(port ^ (kMagicCookie >> 16));
  a.port = port;
  for (std::size_t i = 0; i < len; ++i) {
    a.ip[i] = static_cast<std::uint8_t>(at(v, 4 + i) ^ (xored ? key[i] : 0));
  }
  return a;
}

}  // namespace

std::uint32_t crc32(std::span<const std::byte> data) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::byte b : data) {
    crc ^= std::to_integer<std::uint8_t>(b);
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

std::vector<std::byte> encodeBindingRequest(const TransactionId& id) {
  std::vector<std::byte> out;
  out.reserve(kHeaderSize);
  put16(out, kBindingRequest);
  put16(out, 0);
  put32(out, kMagicCookie);
  for (std::uint8_t b : id) out.push_back(std::byte{b});
  return out;
}

std::optional<TransactionId> transactionIdOf(std::span<const std::byte> d) {
  if (d.size() < kHeaderSize) return std::nullopt;
  TransactionId id;
  for (std::size_t i = 0; i < id.size(); ++i) id[i] = at(d, 8 + i);
  return id;
}

std::optional<BindingResponse> parseBindingResponse(std::span<const std::byte> d) {
  if (!headerOk(d)) return std::nullopt;
  const std::uint16_t type = be16(d, 0);
  if (type != kBindingSuccess && type != kBindingError) return std::nullopt;
  BindingResponse r;
  r.success = type == kBindingSuccess;
  r.id = *transactionIdOf(d);

  std::optional<NetAddress> xor_mapped;
  std::optional<NetAddress> mapped;
  bool have_error = false;
  bool after_integrity = false;
  std::size_t pos = kHeaderSize;
  while (pos < d.size()) {
    if (d.size() - pos < 4) return std::nullopt;
    const std::uint16_t at_type = be16(d, pos);
    const std::size_t len = be16(d, pos + 2);
    const std::size_t padded = (len + 3) & ~std::size_t{3};
    if (d.size() - pos - 4 < padded) return std::nullopt;
    const auto value = d.subspan(pos + 4, len);

    if (at_type == attr::kFingerprint) {
      // Last, 4 bytes, and the CRC of everything before it (the header length includes it).
      if (len != 4 || pos + 8 != d.size()) return std::nullopt;
      if ((crc32(d.first(pos)) ^ kFingerprintXor) != be32(d, pos + 4)) return std::nullopt;
      break;
    }
    if (after_integrity) {  // §14.5: everything after MESSAGE-INTEGRITY but FINGERPRINT is ignored
      pos += 4 + padded;
      continue;
    }
    if (at_type < 0x8000 && !knownRequired(at_type)) return std::nullopt;
    {
      switch (at_type) {
        case attr::kXorMappedAddress:
          if (!xor_mapped) {
            xor_mapped = readAddress(value, true, r.id);
            if (!xor_mapped) return std::nullopt;
          }
          break;
        case attr::kMappedAddress:
          if (!mapped) {
            mapped = readAddress(value, false, r.id);
            if (!mapped) return std::nullopt;
          }
          break;
        case attr::kErrorCode:
          if (!have_error) {
            if (len < 4) return std::nullopt;
            const unsigned cls = at(value, 2) & 0x07u;
            const unsigned number = at(value, 3);
            if (cls < 3 || cls > 6 || number > 99) return std::nullopt;
            r.error_code = static_cast<std::uint16_t>(cls * 100 + number);
            have_error = true;
          }
          break;
        case attr::kMessageIntegrity:
        case attr::kMessageIntegritySha256:
          after_integrity = true;
          break;
        default:
          break;
      }
    }
    pos += 4 + padded;
  }
  if (r.success) r.mapped = xor_mapped ? xor_mapped : mapped;
  return r;
}

}  // namespace mpt::net::wire::stun
