#include "mpt/net/candidates.h"

#include <algorithm>
#include <array>
#include <charconv>

namespace mpt::net {

namespace {

bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
unsigned hexValue(char c) {
  if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
  if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
  return static_cast<unsigned>(c - 'A' + 10);
}

std::optional<std::array<std::uint8_t, 4>> parseV4(std::string_view s) {
  std::array<std::uint8_t, 4> out{};
  std::size_t part = 0;
  std::size_t i = 0;
  while (part < 4) {
    const std::size_t start = i;
    unsigned v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
      v = v * 10 + static_cast<unsigned>(s[i] - '0');
      if (v > 255 || i - start >= 3) return std::nullopt;
      ++i;
    }
    if (i == start) return std::nullopt;
    if (i - start > 1 && s[start] == '0') return std::nullopt;  // no leading zeros (octal ambiguity)
    out[part++] = static_cast<std::uint8_t>(v);
    if (part < 4) {
      if (i >= s.size() || s[i] != '.') return std::nullopt;
      ++i;
    }
  }
  if (i != s.size()) return std::nullopt;
  return out;
}

// RFC 4291 §2.2 text forms, including "::" and a trailing dotted IPv4 part.
std::optional<std::array<std::uint8_t, 16>> parseV6(std::string_view s) {
  std::array<std::uint16_t, 8> groups{};
  std::size_t count = 0;
  std::optional<std::size_t> gap;  // group index where "::" stands
  std::size_t i = 0;
  if (s.starts_with("::")) {
    gap = 0;
    i = 2;
    if (i == s.size()) return std::array<std::uint8_t, 16>{};
  } else if (s.starts_with(":")) {
    return std::nullopt;
  }
  while (i < s.size()) {
    if (count == 8) return std::nullopt;
    // A dotted IPv4 tail takes the last two groups.
    const std::size_t next_colon = s.find(':', i);
    const std::string_view token = s.substr(i, next_colon == std::string_view::npos ? std::string_view::npos : next_colon - i);
    if (next_colon == std::string_view::npos && token.find('.') != std::string_view::npos) {
      const auto v4 = parseV4(token);
      if (!v4 || count > 6) return std::nullopt;
      groups[count++] = static_cast<std::uint16_t>(((*v4)[0] << 8) | (*v4)[1]);
      groups[count++] = static_cast<std::uint16_t>(((*v4)[2] << 8) | (*v4)[3]);
      i = s.size();
      break;
    }
    if (token.empty() || token.size() > 4) return std::nullopt;
    unsigned v = 0;
    for (char c : token) {
      if (!isHex(c)) return std::nullopt;
      v = v * 16 + hexValue(c);
    }
    groups[count++] = static_cast<std::uint16_t>(v);
    i += token.size();
    if (i == s.size()) break;
    // s[i] == ':'
    if (i + 1 < s.size() && s[i + 1] == ':') {
      if (gap) return std::nullopt;  // only one "::"
      gap = count;
      i += 2;
      if (i == s.size()) break;
    } else {
      ++i;
      if (i == s.size()) return std::nullopt;  // a trailing single ':'
    }
  }
  std::array<std::uint16_t, 8> full{};
  if (gap) {
    if (count >= 8) return std::nullopt;  // "::" must stand for at least one group
    const std::size_t tail = count - *gap;
    for (std::size_t k = 0; k < *gap; ++k) full[k] = groups[k];
    for (std::size_t k = 0; k < tail; ++k) full[8 - tail + k] = groups[*gap + k];
  } else {
    if (count != 8) return std::nullopt;
    full = groups;
  }
  std::array<std::uint8_t, 16> out{};
  for (std::size_t k = 0; k < 8; ++k) {
    out[2 * k] = static_cast<std::uint8_t>(full[k] >> 8);
    out[2 * k + 1] = static_cast<std::uint8_t>(full[k] & 0xFF);
  }
  return out;
}

std::optional<std::uint16_t> parsePort(std::string_view s) {
  if (s.empty() || s.size() > 5 || (s.size() > 1 && s[0] == '0')) return std::nullopt;
  unsigned v = 0;
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || p != s.data() + s.size() || v == 0 || v > 65535) return std::nullopt;
  return static_cast<std::uint16_t>(v);
}

bool validHostName(std::string_view h) {
  // RFC 1123 labels: letters, digits and hyphens, 1-63 characters, not starting or ending with a
  // hyphen; at most 253 characters in all. Enough to keep junk away from getaddrinfo.
  if (h.empty() || h.size() > 253) return false;
  std::size_t label = 0;
  for (std::size_t i = 0; i < h.size(); ++i) {
    const char c = h[i];
    if (c == '.') {
      if (label == 0 || h[i - 1] == '-') return false;
      label = 0;
      continue;
    }
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
    if (!ok || (label == 0 && c == '-') || ++label > 63) return false;
  }
  return h.back() != '-' && h.back() != '.';
}

}  // namespace

bool addCandidate(std::vector<Candidate>& list, const Candidate& c) {
  if (list.size() >= kMaxCandidates) return false;
  if (std::any_of(list.begin(), list.end(), [&](const Candidate& x) { return x.address == c.address; })) return false;
  list.push_back(c);
  return true;
}

std::optional<NetAddress> parseIpLiteral(std::string_view text) {
  NetAddress a;
  if (const auto v4 = parseV4(text)) {
    a.family = NetAddress::Family::ipv4;
    std::copy(v4->begin(), v4->end(), a.ip.begin());
    return a;
  }
  if (const auto v6 = parseV6(text)) {
    a.family = NetAddress::Family::ipv6;
    a.ip = *v6;
    return a;
  }
  return std::nullopt;
}

std::optional<HostPort> parseHostPort(std::string_view text) {
  HostPort hp;
  std::string_view host;
  std::string_view port;
  if (text.starts_with('[')) {
    const std::size_t close = text.find(']');
    if (close == std::string_view::npos || close + 1 >= text.size() || text[close + 1] != ':') return std::nullopt;
    host = text.substr(1, close - 1);
    port = text.substr(close + 2);
    const auto lit = parseIpLiteral(host);
    if (!lit || lit->family != NetAddress::Family::ipv6) return std::nullopt;
    hp.literal = lit;
  } else {
    const std::size_t colon = text.rfind(':');
    if (colon == std::string_view::npos) return std::nullopt;
    host = text.substr(0, colon);
    port = text.substr(colon + 1);
    if (host.find(':') != std::string_view::npos) return std::nullopt;  // bare IPv6 needs brackets
    hp.literal = parseIpLiteral(host);
    if (!hp.literal && !validHostName(host)) return std::nullopt;
  }
  const auto p = parsePort(port);
  if (!p) return std::nullopt;
  hp.port = *p;
  hp.host = std::string(host);
  if (hp.literal) hp.literal->port = hp.port;
  return hp;
}

std::optional<NetAddress> parseCandidateIp(std::string_view text) {
  if (text.find(':') != std::string_view::npos && text.find('.') != std::string_view::npos) return std::nullopt;
  const auto a = parseIpLiteral(text);
  if (!a) return std::nullopt;
  const auto& b = a->ip;
  const auto zero = [&](std::size_t n) { return std::all_of(b.begin(), b.begin() + n, [](std::uint8_t x) { return x == 0; }); };
  if (a->family == NetAddress::Family::ipv6) {
    const bool mapped = zero(10) && b[10] == 0xFF && b[11] == 0xFF;
    return mapped || zero(16) || b[0] == 0xFF ? std::nullopt : a;
  }
  const bool multicast = b[0] >= 224 && b[0] <= 239;
  const bool broadcast = b[0] == 255 && b[1] == 255 && b[2] == 255 && b[3] == 255;
  return b[0] == 0 || multicast || broadcast ? std::nullopt : a;
}

bool isLocalAddress(const NetAddress& a) {
  const auto& b = a.ip;
  if (a.family == NetAddress::Family::ipv6) {
    const bool loopback = b[15] == 1 && std::all_of(b.begin(), b.begin() + 15, [](std::uint8_t x) { return x == 0; });
    return (b[0] & 0xFE) == 0xFC || (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) || loopback;
  }
  return b[0] == 10 || b[0] == 127 || (b[0] == 172 && b[1] >= 16 && b[1] <= 31) || (b[0] == 192 && b[1] == 168) ||
         (b[0] == 169 && b[1] == 254);
}

bool isHostAddress(const NetAddress& a) {
  const auto& b = a.ip;
  const auto zero = [&](std::size_t n) { return std::all_of(b.begin(), b.begin() + n, [](std::uint8_t x) { return x == 0; }); };
  if (a.family == NetAddress::Family::ipv4) {
    return b[0] != 0 && b[0] != 127 && b[0] < 224 && !(b[0] == 169 && b[1] == 254);
  }
  if (a.family != NetAddress::Family::ipv6) return false;
  const bool mapped = zero(10) && b[10] == 0xFF && b[11] == 0xFF;
  const bool link_local = b[0] == 0xFE && (b[1] & 0xC0) == 0x80;
  return !mapped && !link_local && b[0] != 0xFF && !(zero(15) && b[15] <= 1);
}

std::string formatAddress(const NetAddress& a) {
  std::string out;
  if (a.family == NetAddress::Family::ipv4) {
    for (std::size_t i = 0; i < 4; ++i) {
      if (i) out += '.';
      out += std::to_string(a.ip[i]);
    }
  } else if (a.family == NetAddress::Family::ipv6) {
    std::array<unsigned, 8> g{};
    for (std::size_t k = 0; k < 8; ++k) g[k] = (static_cast<unsigned>(a.ip[2 * k]) << 8) | a.ip[2 * k + 1];
    // RFC 5952: the longest run of two or more zero groups becomes "::" (the first if tied).
    std::size_t best = 8, best_len = 0;
    for (std::size_t k = 0; k < 8;) {
      if (g[k] != 0) {
        ++k;
        continue;
      }
      std::size_t e = k;
      while (e < 8 && g[e] == 0) ++e;
      if (e - k > best_len && e - k >= 2) {
        best = k;
        best_len = e - k;
      }
      k = e;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    out += '[';
    for (std::size_t k = 0; k < 8; ++k) {
      if (k == best) {
        out += "::";
        k += best_len - 1;
        continue;
      }
      if (k != 0 && !(best_len != 0 && k == best + best_len)) out += ':';
      bool started = false;
      for (int shift = 12; shift >= 0; shift -= 4) {
        const unsigned nib = (g[k] >> shift) & 0xF;
        if (nib != 0 || started || shift == 0) {
          out += kHex[nib];
          started = true;
        }
      }
    }
    out += ']';
  } else {
    out += "sim:" + std::to_string(a.simEndpoint());
  }
  out += ':' + std::to_string(a.port);
  return out;
}

}  // namespace mpt::net
