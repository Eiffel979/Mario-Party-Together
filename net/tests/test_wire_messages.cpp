#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "mpt/net/wire/messages.h"

using namespace mpt::net::wire;

namespace {

std::vector<std::byte> filled(std::size_t n, int value) { return std::vector<std::byte>(n, static_cast<std::byte>(value)); }

MessageView msg(std::uint16_t type, std::uint8_t flags, std::span<const std::byte> body) {
  MessageView m;
  m.type = type;
  m.flags = flags;
  m.body = body;
  return m;
}

MessageView frag(std::uint16_t id, std::uint16_t index, std::uint16_t count, std::span<const std::byte> body,
                 std::uint16_t type = 0x0101) {
  MessageView m = msg(type, kFlagReliable | kFlagFragment, body);
  m.frag_msg_id = id;
  m.frag_index = index;
  m.frag_count = count;
  return m;
}

}  // namespace

TEST_CASE("a message stream round-trips every header variant") {
  const auto a = filled(3, 0x11);
  const auto b = filled(0, 0);
  const auto c = filled(40, 0x33);
  MessageStreamWriter w(DataPrefix{0xABCDEF, 0x80000001u});
  MessageView ma = msg(0x0201, 0, a);
  MessageView mb = msg(0x0102, kFlagReliable | kFlagCritical, b);
  mb.rel_seq = 0xFFFE;
  MessageView mc = frag(7, 1, 3, c);
  mc.rel_seq = 9;
  REQUIRE(w.add(ma));
  REQUIRE(w.add(mb));
  REQUIRE(w.add(mc));

  MessageStreamReader r(w.payload());
  REQUIRE(r.prefix());
  CHECK(r.prefix()->ack == 0xABCDEF);
  CHECK(r.prefix()->ack_bits == 0x80000001u);
  MessageView m;
  REQUIRE(r.next(m) == MessageStreamReader::Next::message);
  CHECK(m.type == 0x0201);
  CHECK_FALSE(m.reliable());
  CHECK(std::vector<std::byte>(m.body.begin(), m.body.end()) == a);
  REQUIRE(r.next(m) == MessageStreamReader::Next::message);
  CHECK(m.type == 0x0102);
  CHECK(m.reliable());
  CHECK(m.critical());
  CHECK(m.rel_seq == 0xFFFE);
  CHECK(m.body.empty());
  REQUIRE(r.next(m) == MessageStreamReader::Next::message);
  CHECK(m.fragment());
  CHECK(m.rel_seq == 9);
  CHECK(m.frag_msg_id == 7);
  CHECK(m.frag_index == 1);
  CHECK(m.frag_count == 3);
  CHECK(m.body.size() == 40);
  CHECK(r.next(m) == MessageStreamReader::Next::end);
  CHECK(r.next(m) == MessageStreamReader::Next::end);
}

TEST_CASE("the writer refuses what does not fit or is not allowed") {
  MessageStreamWriter w(DataPrefix{});
  CHECK(w.empty());
  CHECK(w.maxBody(0) == kMaxBody - kDataPrefixSize - 5);
  const auto exact = filled(w.maxBody(0), 1);
  const auto unreliable_fragment_body = filled(1, 0);
  CHECK_FALSE(w.add(msg(1, kFlagFragment, unreliable_fragment_body)));  // fragments must be reliable
  CHECK_FALSE(w.add(msg(1, 0x08, unreliable_fragment_body)));           // unknown flag
  const auto too_big = filled(w.maxBody(0) + 1, 1);
  CHECK_FALSE(w.add(msg(1, 0, too_big)));
  CHECK(w.empty());
  CHECK(w.add(msg(1, 0, exact)));
  CHECK(w.payload().size() == kMaxBody);
  CHECK(w.maxBody(0) == 0);
  CHECK_FALSE(w.add(msg(1, 0, {})));
}

TEST_CASE("the reader rejects truncation, bad flags and size limits") {
  MessageStreamWriter w(DataPrefix{1, 2});
  const auto body = filled(10, 7);
  REQUIRE(w.add(msg(5, kFlagReliable, body)));
  const auto& good = w.payload();
  MessageView m;

  SUBCASE("too short for the prefix") {
    MessageStreamReader r{std::span(good).first(kDataPrefixSize - 1)};
    CHECK_FALSE(r.prefix());
    CHECK(r.next(m) == MessageStreamReader::Next::malformed);
  }
  SUBCASE("prefix only is an empty stream") {
    MessageStreamReader r{std::span(good).first(kDataPrefixSize)};
    CHECK(r.prefix());
    CHECK(r.next(m) == MessageStreamReader::Next::end);
  }
  SUBCASE("every truncation inside the message is malformed") {
    for (std::size_t n = kDataPrefixSize + 1; n < good.size(); ++n) {
      CAPTURE(n);
      MessageStreamReader r{std::span(good).first(n)};
      CHECK(r.next(m) == MessageStreamReader::Next::malformed);
      CHECK(r.next(m) == MessageStreamReader::Next::malformed);  // sticky
    }
  }
  SUBCASE("unknown flag bits") {
    auto bad = good;
    bad[kDataPrefixSize + 2] = std::byte{0x81};
    MessageStreamReader r(bad);
    CHECK(r.next(m) == MessageStreamReader::Next::malformed);
  }
  SUBCASE("a fragment that is not reliable") {
    auto bad = good;
    bad[kDataPrefixSize + 2] = std::byte{kFlagFragment};
    MessageStreamReader r(bad);
    CHECK(r.next(m) == MessageStreamReader::Next::malformed);
  }
  SUBCASE("a length past the end") {
    auto bad = good;
    bad[kDataPrefixSize + 3] = std::byte{11};
    MessageStreamReader r(bad);
    CHECK(r.next(m) == MessageStreamReader::Next::malformed);
  }
  SUBCASE("a payload longer than kMaxBody") {
    std::vector<std::byte> big(kMaxBody + 1, std::byte{0});
    MessageStreamReader r(big);
    CHECK_FALSE(r.prefix());
    CHECK(r.next(m) == MessageStreamReader::Next::malformed);
  }
}

TEST_CASE("reassembly puts fragments back together in any order") {
  Reassembler re;
  Reassembler::Complete out;
  const auto p0 = filled(100, 0xA0), p1 = filled(100, 0xA1), p2 = filled(5, 0xA2);
  CHECK(re.add(frag(3, 2, 3, p2), 0, out) == Reassembler::Result::pending);
  CHECK(re.add(frag(3, 0, 3, p0), 1, out) == Reassembler::Result::pending);
  CHECK(re.inProgress() == 1);
  REQUIRE(re.add(frag(3, 1, 3, p1), 2, out) == Reassembler::Result::complete);
  CHECK(out.type == 0x0101);
  CHECK(out.flags == kFlagReliable);
  REQUIRE(out.body.size() == 205);
  CHECK(out.body[0] == std::byte{0xA0});
  CHECK(out.body[100] == std::byte{0xA1});
  CHECK(out.body[204] == std::byte{0xA2});
  CHECK(re.inProgress() == 0);
}

TEST_CASE("reassembly rejects inconsistent or oversized fragments") {
  Reassembler::Complete out;
  const auto p = filled(10, 1);
  const auto q = filled(10, 2);
  Reassembler re;
  CHECK(re.add(frag(1, 0, 1, p), 0, out) == Reassembler::Result::malformed);    // count < 2
  CHECK(re.add(frag(1, 0, 65, p), 0, out) == Reassembler::Result::malformed);   // count > 64
  CHECK(re.add(frag(1, 3, 3, p), 0, out) == Reassembler::Result::malformed);    // index >= count
  CHECK(re.add(msg(1, kFlagReliable, p), 0, out) == Reassembler::Result::malformed);  // not a fragment
  REQUIRE(re.add(frag(1, 0, 3, p), 0, out) == Reassembler::Result::pending);
  CHECK(re.add(frag(1, 1, 4, p), 0, out) == Reassembler::Result::malformed);    // count changed
  CHECK(re.add(frag(1, 1, 3, p, 0x0102), 0, out) == Reassembler::Result::malformed);  // type changed
  CHECK(re.add(frag(1, 0, 3, p), 0, out) == Reassembler::Result::pending);      // identical repeat
  CHECK(re.add(frag(1, 0, 3, q), 0, out) == Reassembler::Result::malformed);    // different repeat
  CHECK(re.add(frag(1, 1, 3, {}), 0, out) == Reassembler::Result::malformed);   // empty, not last

  Reassembler big;
  const auto chunk = filled(Reassembler::kMaxMessage / 2, 3);
  REQUIRE(big.add(frag(2, 0, 3, chunk), 0, out) == Reassembler::Result::pending);
  REQUIRE(big.add(frag(2, 1, 3, chunk), 0, out) == Reassembler::Result::pending);
  CHECK(big.add(frag(2, 2, 3, p), 0, out) == Reassembler::Result::malformed);  // over 64 KiB
}

TEST_CASE("at most four reassemblies run at once") {
  Reassembler re;
  Reassembler::Complete out;
  const auto p = filled(4, 1);
  for (std::uint16_t id = 0; id < 4; ++id) CHECK(re.add(frag(id, 0, 2, p), 0, out) == Reassembler::Result::pending);
  CHECK(re.add(frag(9, 0, 2, p), 0, out) == Reassembler::Result::malformed);
  CHECK(re.add(frag(0, 1, 2, p), 0, out) == Reassembler::Result::complete);  // frees a slot
  CHECK(re.add(frag(9, 0, 2, p), 0, out) == Reassembler::Result::pending);
}

TEST_CASE("the reassembly timeout counts from the last fragment received") {
  Reassembler re;
  Reassembler::Complete out;
  const auto p = filled(4, 1);
  REQUIRE(re.add(frag(1, 0, 3, p), 0, out) == Reassembler::Result::pending);
  REQUIRE(re.add(frag(1, 1, 3, p), 9'000'000, out) == Reassembler::Result::pending);
  CHECK_FALSE(re.timedOut(18'999'999));  // 10 s after the first, not after the last
  CHECK(re.timedOut(19'000'000));
  CHECK(re.inProgress() == 0);
}

TEST_CASE("the replay window accepts each sequence once and nothing too old") {
  ReplayWindow w;
  CHECK_FALSE(w.highest());
  CHECK(w.fresh(5));
  w.accept(5);
  CHECK_FALSE(w.fresh(5));
  CHECK(w.fresh(4));  // older but inside the window and unseen
  w.accept(4);
  CHECK_FALSE(w.fresh(4));
  w.accept(2000);
  CHECK(*w.highest() == 2000);
  CHECK_FALSE(w.fresh(976));  // 2000 - 976 = 1024: out of the window
  CHECK(w.fresh(977));
  CHECK_FALSE(w.fresh(2000));
  w.accept(977);
  CHECK_FALSE(w.fresh(977));
  // Advancing by less than the window keeps old marks only for sequences still inside it.
  w.accept(2001);
  CHECK_FALSE(w.fresh(977));  // 2001 - 977 = 1024: now out of the window
  CHECK(w.fresh(1999));
  // A slot reused for a newer sequence is cleared when the window advances over it.
  ReplayWindow v;
  v.accept(0);
  v.accept(1024);
  CHECK_FALSE(v.fresh(0));  // too old
  CHECK(v.fresh(1023));
  v.accept(1023);
  v.accept(2047);
  CHECK(v.fresh(1100));  // its bit position was used by 76 earlier, and cleared on advance
}
