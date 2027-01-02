#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/net/candidates.h"
#include "mpt/net/crypto/noise.h"
#include "mpt/net/direct_invite.h"

using namespace mpt::net;

namespace {

constexpr std::string_view kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

NetAddress at(const char* ip, std::uint16_t port = 40000) {
  auto a = parseIpLiteral(ip);
  REQUIRE(a);
  a->port = port;
  return *a;
}

DirectInvite invite(std::vector<NetAddress> addresses) {
  REQUIRE(crypto::initialize());
  DirectInvite i;
  i.addresses = std::move(addresses);
  for (std::size_t k = 0; k < i.host_key.size(); ++k) i.host_key[k] = static_cast<std::uint8_t>(k * 7 + 1);
  return i;
}

// The text of any bytes, with a checksum that fits them: what a hostile sender can make.
std::string craft(std::vector<std::uint8_t> bytes, std::uint32_t last_bits = 0) {
  const auto sum = crypto::sha256(std::as_bytes(std::span(bytes)));
  bytes.insert(bytes.end(), sum.begin(), sum.begin() + 4);
  std::string out = "MPT";
  std::uint32_t acc = 0;
  int bits = 0;
  for (const std::uint8_t b : bytes) {
    acc = (acc << 8 | b) & 0xFFFF;
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      out += kAlphabet[(acc >> bits) & 31];
    }
  }
  if (bits > 0) out += kAlphabet[((acc << (5 - bits)) | last_bits) & 31];
  return out;
}

// The bytes of a good invite to 198.51.100.7:40000, without the checksum.
std::vector<std::uint8_t> goodBytes() {
  std::vector<std::uint8_t> b{1, 0, 198, 51, 100, 7, 0x40, 0x9C};
  for (std::size_t k = 0; k < 32; ++k) b.push_back(static_cast<std::uint8_t>(k * 7 + 1));
  return b;
}

}  // namespace

TEST_CASE("direct invite: one or two addresses of either family come back as they were") {
  const std::vector<std::vector<NetAddress>> cases{
      {at("192.168.1.20")},
      {at("2001:db8::5")},
      {at("203.0.113.5"), at("192.168.1.20")},
      {at("2001:db8::5"), at("192.168.1.20")},
      {at("203.0.113.5"), at("fd00::20")},
      {at("2001:db8::5"), at("fd00::20")},
  };
  for (std::size_t i = 0; i < cases.size(); ++i) {
    CAPTURE(i);
    for (const std::uint16_t port : {std::uint16_t{1}, std::uint16_t{40000}, std::uint16_t{65535}}) {
      auto addresses = cases[i];
      for (auto& a : addresses) a.port = port;
      const DirectInvite in = invite(addresses);
      const std::string text = encodeDirectInvite(in);
      REQUIRE_FALSE(text.empty());
      CHECK(text.size() <= kMaxDirectInviteText);
      const auto out = decodeDirectInvite(text);
      REQUIRE(out);
      CHECK(*out == in);
    }
  }
  // The layout is fixed: this is what the header describes.
  CHECK(encodeDirectInvite(invite({at("198.51.100.7")})) == craft(goodBytes()));
}

TEST_CASE("direct invite: the longest one has 122 characters, within the 200 that the screens allow") {
  auto in = invite({at("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", 65535), at("fdff:ffff:ffff:ffff:ffff:ffff:ffff:fffe", 65535)});
  // ff00::/8 is multicast, so the highest address a PC can have starts with fe.
  CHECK(encodeDirectInvite(in).empty());
  in.addresses[0] = at("feff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", 65535);
  in.host_key.fill(0xFF);
  const std::string text = encodeDirectInvite(in);
  CHECK(text.size() == 122);
  static_assert(kMaxDirectInviteText == 122 && kMaxDirectInviteText <= 200);
  const auto out = decodeDirectInvite(text);
  REQUIRE(out);
  CHECK(*out == in);
}

TEST_CASE("direct invite: the router opened another port than this PC's (UPnP)") {
  // Public address first, as the room owner offers it.
  const DirectInvite in = invite({at("203.0.113.5", 51234), at("192.168.1.20", 40000)});
  auto out = decodeDirectInvite(encodeDirectInvite(in));
  REQUIRE(out);
  REQUIRE(out->addresses.size() == 2);
  CHECK(out->addresses[0] == at("203.0.113.5", 51234));
  CHECK(out->addresses[1] == at("192.168.1.20", 40000));
  // Two that differ in the port only.
  const DirectInvite same = invite({at("203.0.113.5", 51234), at("203.0.113.5", 40000)});
  out = decodeDirectInvite(encodeDirectInvite(same));
  REQUIRE(out);
  CHECK(*out == same);
}

TEST_CASE("direct invite: pasting leaves spaces, line breaks and other traces") {
  const DirectInvite in = invite({at("203.0.113.5"), at("192.168.1.20")});
  const std::string text = encodeDirectInvite(in);
  std::string spread = "\xEF\xBB\xBF \t";
  for (std::size_t i = 0; i < text.size(); ++i) {
    spread += text[i];
    if (i % 9 == 0) spread += "\r\n";
    if (i % 11 == 0) spread += "-";
    if (i % 13 == 0) spread += "\xE2\x80\x8B\xC2\xA0";
  }
  spread += "\xE2\x80\xA8\n\n";
  auto got = decodeDirectInvite(spread);
  REQUIRE(got);
  CHECK(*got == in);
  std::string lower = text;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
  got = decodeDirectInvite(lower);
  REQUIRE(got);
  CHECK(*got == in);
  // Typed from paper: O for 0, I or L for 1.
  std::string typed = text;
  bool l = false;
  for (char& c : typed) {
    if (c == '0') c = 'O';
    if (c == '1') c = (l = !l) ? 'l' : 'I';
  }
  REQUIRE(typed != text);
  got = decodeDirectInvite(typed);
  REQUIRE(got);
  CHECK(*got == in);
}

TEST_CASE("direct invite: one wrong, missing, extra or swapped character is noticed") {
  const std::string text = encodeDirectInvite(invite({at("203.0.113.5"), at("192.168.1.20")}));
  int accepted = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    for (const char c : kAlphabet) {
      std::string t = text;
      if (t[i] == c) continue;
      t[i] = c;
      accepted += decodeDirectInvite(t).has_value();
    }
    std::string cut = text;
    cut.erase(i, 1);
    if (cut != text) accepted += decodeDirectInvite(cut).has_value();
    accepted += decodeDirectInvite(text.substr(0, i)).has_value();
    accepted += decodeDirectInvite(text.substr(i + 1)).has_value();
    if (i + 1 < text.size() && text[i] != text[i + 1]) {
      std::string swapped = text;
      std::swap(swapped[i], swapped[i + 1]);
      accepted += decodeDirectInvite(swapped).has_value();
    }
  }
  CHECK(accepted == 0);
  CHECK_FALSE(decodeDirectInvite(text + "0"));
  CHECK_FALSE(decodeDirectInvite(text + text));
}

TEST_CASE("direct invite: hostile text") {
  REQUIRE(crypto::initialize());
  REQUIRE(decodeDirectInvite(craft(goodBytes())));  // the base of the cases below
  for (const std::string& t :
       {std::string(), std::string("MPT"), std::string("MPT0"), std::string(" \n"), std::string("ABCD-EFGH"),
        std::string("https://example.invalid/"), std::string(100'000, 'M'), std::string(100'000, ' '),
        std::string(1, '\0'), std::string("\xFF\xFE\xC2"), std::string("\xE2\x80")}) {
    CAPTURE(t.substr(0, 40));
    CHECK_FALSE(decodeDirectInvite(t));
  }
  const std::string good = craft(goodBytes());
  CHECK(decodeDirectInvite(good + std::string(kMaxDirectInviteInput - good.size(), ' ')));
  CHECK_FALSE(decodeDirectInvite(good + std::string(kMaxDirectInviteInput - good.size() + 1, ' ')));
  CHECK_FALSE(decodeDirectInvite(good + "U"));  // not in the alphabet
  CHECK_FALSE(decodeDirectInvite(good + std::string(1, '\0')));

  // The checksum fits, the contents do not.
  const auto with = [](std::size_t at_byte, std::vector<std::uint8_t> v) {
    auto b = goodBytes();
    std::copy(v.begin(), v.end(), b.begin() + static_cast<std::ptrdiff_t>(at_byte));
    return craft(std::move(b));
  };
  CHECK_FALSE(decodeDirectInvite(with(0, {2})));     // another version
  CHECK_FALSE(decodeDirectInvite(with(0, {0})));
  CHECK_FALSE(decodeDirectInvite(with(1, {1})));     // IPv6, but the bytes of IPv4
  CHECK_FALSE(decodeDirectInvite(with(1, {2})));     // two, but the bytes of one
  CHECK_FALSE(decodeDirectInvite(with(1, {4})));     // the family of a second one that is not there
  CHECK_FALSE(decodeDirectInvite(with(1, {8})));     // an unknown bit
  CHECK_FALSE(decodeDirectInvite(with(6, {0, 0})));  // port 0
  for (const std::vector<std::uint8_t>& ip : std::vector<std::vector<std::uint8_t>>{
           {0, 0, 0, 0}, {127, 0, 0, 1}, {169, 254, 1, 1}, {224, 0, 0, 1}, {255, 255, 255, 255}}) {
    CAPTURE(static_cast<int>(ip[0]));
    CHECK_FALSE(decodeDirectInvite(with(2, ip)));
  }
  CHECK_FALSE(decodeDirectInvite(with(8, std::vector<std::uint8_t>(32, 0))));  // no key
  auto longer = goodBytes();
  longer.push_back(0);
  CHECK_FALSE(decodeDirectInvite(craft(longer)));
  auto shorter = goodBytes();
  shorter.pop_back();
  CHECK_FALSE(decodeDirectInvite(craft(shorter)));
  auto twice = goodBytes();
  twice[1] = 2;
  twice.insert(twice.begin() + 8, {198, 51, 100, 7, 0x40, 0x9C});
  CHECK_FALSE(decodeDirectInvite(craft(twice)));
  twice[12] = 0x41;  // the same address with another port is another address
  CHECK(decodeDirectInvite(craft(twice)));
  twice[12] = 0x40;
  twice[11] = 8;
  CHECK(decodeDirectInvite(craft(twice)));
  // 44 bytes are 352 bits in 71 characters: the last three bits must be 0, so one invite has one text.
  CHECK_FALSE(decodeDirectInvite(craft(goodBytes(), 1)));
}

TEST_CASE("direct invite: nothing is written for an invite that cannot work") {
  CHECK(encodeDirectInvite(invite({})).empty());
  CHECK(encodeDirectInvite(invite({at("10.0.0.1"), at("10.0.0.2"), at("10.0.0.3")})).empty());
  CHECK(encodeDirectInvite(invite({at("10.0.0.1"), at("10.0.0.1")})).empty());
  CHECK(encodeDirectInvite(invite({at("10.0.0.1", 0)})).empty());
  CHECK(encodeDirectInvite(invite({at("10.0.0.1"), at("10.0.0.2", 0)})).empty());
  CHECK(encodeDirectInvite(invite({at("127.0.0.1")})).empty());
  CHECK(encodeDirectInvite(invite({at("fe80::1")})).empty());
  CHECK(encodeDirectInvite(invite({at("10.0.0.1"), at("::1")})).empty());
  CHECK(encodeDirectInvite(invite({NetAddress::sim(1)})).empty());
  auto scoped = at("fd00::1");
  scoped.scope_id = 3;
  CHECK(encodeDirectInvite(invite({scoped})).empty());
  auto keyless = invite({at("10.0.0.1")});
  keyless.host_key = {};
  CHECK(encodeDirectInvite(keyless).empty());
}
