#include "mpt/net/direct_invite.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <utility>

#include "mpt/net/candidates.h"
#include "mpt/net/wire/byte_io.h"

namespace mpt::net {

namespace {

constexpr std::string_view kPrefix = "MPT";
constexpr std::string_view kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr std::uint8_t kVersion = 1;
constexpr std::uint8_t kFirstV6 = 1;
constexpr std::uint8_t kSecond = 2;
constexpr std::uint8_t kSecondV6 = 4;
constexpr std::size_t kCheckSize = 4;
constexpr std::size_t kMaxBytes = 4 + 2 * 16 + 32 + kCheckSize;
static_assert(kPrefix.size() + (kMaxBytes * 8 + 4) / 5 == kMaxDirectInviteText);

bool valid(const DirectInvite& i) {
  if (i.addresses.empty() || i.addresses.size() > 2) return false;
  const std::uint16_t port = i.addresses[0].port;
  for (const NetAddress& a : i.addresses) {
    if (!isHostAddress(a) || a.scope_id != 0 || a.port == 0 || a.port != port) return false;
  }
  if (i.addresses.size() == 2 && i.addresses[0] == i.addresses[1]) return false;
  return i.host_key != crypto::Key32{};
}

std::string toText(std::span<const std::byte> bytes) {
  std::string out(kPrefix);
  std::uint32_t acc = 0;
  int bits = 0;
  for (std::byte b : bytes) {
    acc = (acc << 8 | std::to_integer<std::uint32_t>(b)) & 0xFFFF;
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      out += kAlphabet[(acc >> bits) & 31];
    }
  }
  if (bits > 0) out += kAlphabet[(acc << (5 - bits)) & 31];
  return out;
}

// The length of a character at `i` that pasting leaves behind and nobody sees, or 0.
std::size_t skippable(std::string_view s, std::size_t i) {
  const char c = s[i];
  if (c == ' ' || (c >= '\t' && c <= '\r') || c == '-') return 1;
  for (std::string_view unseen : {std::string_view("\xC2\xA0"), std::string_view("\xE2\x80\x8B"),
                                        std::string_view("\xE2\x80\xA8"), std::string_view("\xEF\xBB\xBF")}) {
    if (s.substr(i).starts_with(unseen)) return unseen.size();
  }
  return 0;
}

}  // namespace

std::string encodeDirectInvite(const DirectInvite& invite) {
  if (!valid(invite)) return {};
  std::vector<std::byte> bytes;
  wire::ByteWriter w(bytes, kMaxBytes);
  const auto v6 = [&](std::size_t i) { return invite.addresses[i].family == NetAddress::Family::ipv6; };
  const bool second = invite.addresses.size() == 2;
  w.u8(kVersion);
  w.u8(static_cast<std::uint8_t>((v6(0) ? kFirstV6 : 0) | (second ? kSecond : 0) | (second && v6(1) ? kSecondV6 : 0)));
  w.u16(invite.addresses[0].port);
  for (const NetAddress& a : invite.addresses) {
    w.bytes(std::as_bytes(std::span(a.ip)).first(a.family == NetAddress::Family::ipv6 ? 16 : 4));
  }
  w.bytes(std::as_bytes(std::span(invite.host_key)));
  const auto sum = crypto::sha256(bytes);
  w.bytes(std::as_bytes(std::span(sum)).first(kCheckSize));
  return toText(bytes);
}

std::optional<DirectInvite> decodeDirectInvite(std::string_view text) {
  if (text.size() > kMaxDirectInviteInput) return std::nullopt;
  std::string clean;
  for (std::size_t i = 0; i < text.size();) {
    if (const std::size_t n = skippable(text, i); n != 0) {
      i += n;
      continue;
    }
    char c = text[i++];
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    if (kAlphabet.find(c) == std::string_view::npos || clean.size() == kMaxDirectInviteText) return std::nullopt;
    clean += c;
  }
  if (!clean.starts_with(kPrefix)) return std::nullopt;

  std::vector<std::byte> bytes;
  std::uint32_t acc = 0;
  int bits = 0;
  for (char c : std::string_view(clean).substr(kPrefix.size())) {
    acc = (acc << 5 | static_cast<std::uint32_t>(kAlphabet.find(c))) & 0xFFFF;
    bits += 5;
    if (bits >= 8) {
      bits -= 8;
      bytes.push_back(static_cast<std::byte>((acc >> bits) & 0xFF));
    }
  }
  if (bytes.size() <= kCheckSize) return std::nullopt;
  const auto body = std::span<const std::byte>(bytes).first(bytes.size() - kCheckSize);
  const auto sum = crypto::sha256(body);
  if (!std::equal(bytes.end() - kCheckSize, bytes.end(), std::as_bytes(std::span(sum)).begin())) return std::nullopt;

  wire::ByteReader r(body);
  const std::uint8_t version = r.u8();
  const std::uint8_t shape = r.u8();
  const std::uint16_t port = r.u16();
  if (!r.ok() || version != kVersion) return std::nullopt;
  DirectInvite out;
  for (std::size_t i = 0; i < ((shape & kSecond) != 0 ? 2u : 1u); ++i) {
    NetAddress a;
    const bool v6 = (shape & (i == 0 ? kFirstV6 : kSecondV6)) != 0;
    a.family = v6 ? NetAddress::Family::ipv6 : NetAddress::Family::ipv4;
    const auto ip = r.bytes(v6 ? 16 : 4);
    a.port = port;
    if (!r.ok()) return std::nullopt;
    for (std::size_t k = 0; k < ip.size(); ++k) a.ip[k] = std::to_integer<std::uint8_t>(ip[k]);
    out.addresses.push_back(a);
  }
  const auto key = r.bytes(out.host_key.size());
  if (!r.ok() || !r.atEnd()) return std::nullopt;
  for (std::size_t k = 0; k < key.size(); ++k) out.host_key[k] = std::to_integer<std::uint8_t>(key[k]);
  // Only what the encoder writes: this refuses unknown shape bits, unused bits in the last character
  // and addresses nobody can have.
  if (encodeDirectInvite(out) != clean) return std::nullopt;
  return out;
}

}  // namespace mpt::net
