#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/lockstep/transfer.h"

using namespace mpt;
using namespace mpt::net;
using namespace mpt::net::lockstep;

namespace {

StateIdentity identity() {
  StateIdentity id;
  id.build_id.fill(0xB1);
  id.module_sha256.fill(0xB2);
  id.platform = 1;
  id.title = TitleId::mp4;
  id.state_format_version = 3;
  id.state_raw_cap = 4096;
  return id;
}

std::vector<std::byte> bytes(std::size_t n, std::uint8_t seed) {
  std::vector<std::byte> out(n);
  for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<std::byte>(seed + i * 7);
  return out;
}

std::vector<InputFrame> frames(std::size_t n) {
  std::vector<InputFrame> out(n);
  for (std::size_t f = 0; f < n; ++f) {
    out[f].frame = f;
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      out[f].pads[s].connected = 1;
      out[f].pads[s].buttons = static_cast<std::uint32_t>((f / 3 + s) % 5);
      out[f].pads[s].stick_x = static_cast<std::int16_t>(f * 11 + s);
    }
  }
  return out;
}

TransferBegin header(TransferKind kind = TransferKind::state) {
  IdentityCompressor c;
  const auto raw = bytes(kind == TransferKind::trail ? kTrailEntrySize * 4 : 100, 3);
  return makeTransfer(7, kind, kind == TransferKind::state ? TransferPurpose::recovery : TransferPurpose::rejoin, 200,
                      identity(), raw, c, kind == TransferKind::state ? 3 : 0, kind == TransferKind::state ? 3 : 0)
      .header;
}

}  // namespace

TEST_CASE("TransferBegin round-trips and its decoder is canonical") {
  REQUIRE(crypto::initialize());
  const TransferBegin h = header();
  const auto body = encodeTransferBegin(h);
  REQUIRE(body.size() == kTransferBeginSize);
  const auto back = decodeTransferBegin(body);
  REQUIRE(back);
  CHECK(encodeTransferBegin(*back) == body);
  CHECK(back->sha256 == h.sha256);
  CHECK(back->raw_size == 100);

  auto shorter = body;
  shorter.pop_back();
  CHECK_FALSE(decodeTransferBegin(shorter));
  auto zero_id = body;
  for (int i = 0; i < 4; ++i) zero_id[static_cast<std::size_t>(i)] = std::byte{0};
  CHECK_FALSE(decodeTransferBegin(zero_id));
  auto bad_kind = body;
  bad_kind[4] = std::byte{9};
  CHECK_FALSE(decodeTransferBegin(bad_kind));
  auto bad_purpose = body;
  bad_purpose[5] = std::byte{0};
  CHECK_FALSE(decodeTransferBegin(bad_purpose));
  // A title on an object that is not a state.
  auto log = encodeTransferBegin(header(TransferKind::input_log));
  REQUIRE(decodeTransferBegin(log));
  log[6] = std::byte{3};
  CHECK_FALSE(decodeTransferBegin(log));
}

TEST_CASE("TransferBegin names the module for a state and for nothing else (#189)") {
  REQUIRE(crypto::initialize());
  constexpr std::size_t kModuleAt = 4 + 1 + 1 + 1 + 4 + 8 + 32;  // right after build_id
  const auto state = encodeTransferBegin(header());
  REQUIRE(state.size() == 132);
  for (std::size_t i = 0; i < 32; ++i) {
    CHECK(state[kModuleAt - 32 + i] == std::byte{0xB1});
    CHECK(state[kModuleAt + i] == std::byte{0xB2});
  }
  const auto back = decodeTransferBegin(state);
  REQUIRE(back);
  CHECK(back->module_sha256 == identity().module_sha256);
  for (std::size_t n = 0; n < state.size(); ++n) {  // 100 bytes, the old size, among them
    CAPTURE(n);
    CHECK_FALSE(decodeTransferBegin(std::span(state).first(n)));
  }
  auto longer = state;
  longer.push_back(std::byte{0});
  CHECK_FALSE(decodeTransferBegin(longer));

  TransferBegin none = header();
  none.module_sha256 = {};
  CHECK_FALSE(decodeTransferBegin(encodeTransferBegin(none)));
  none.module_sha256[31] = 1;  // one byte set is enough
  CHECK(decodeTransferBegin(encodeTransferBegin(none)));

  StateIdentity other = identity();
  other.module_sha256[31] ^= 1;
  for (const TransferKind kind : {TransferKind::input_log, TransferKind::trail}) {
    CAPTURE(static_cast<int>(kind));
    TransferBegin h = header(kind);  // from an identity that has a module
    if (kind == TransferKind::trail) h.frame = 181;
    CHECK(h.module_sha256 == Sha256{});
    const auto got = decodeTransferBegin(encodeTransferBegin(h));
    REQUIRE(got);
    CHECK(checkTransfer(*got, identity(), JoinKind::public_room, 0, 1000) == TransferCheck::ok);
    CHECK(checkTransfer(*got, other, JoinKind::public_room, 0, 1000) == TransferCheck::ok);  // not compared
    h.module_sha256[31] = 1;
    CHECK_FALSE(decodeTransferBegin(encodeTransferBegin(h)));
  }
}

TEST_CASE("chunks, Resume and their bounds") {
  const auto data = bytes(kChunkSize, 1);
  const auto c = decodeTransferChunk(encodeTransferChunk(5, 32, data));
  REQUIRE(c);
  CHECK(c->transfer_id == 5);
  CHECK(c->offset == 32);
  CHECK(c->bytes.size() == kChunkSize);
  CHECK_FALSE(decodeTransferChunk(encodeTransferChunk(5, 0, bytes(kChunkSize + 1, 1))));
  CHECK_FALSE(decodeTransferChunk(encodeTransferChunk(5, 0, {})));
  CHECK_FALSE(decodeTransferChunk(encodeTransferChunk(0, 0, data)));
  CHECK(decodeResume(encodeResume(1234)) == 1234u);
  CHECK_FALSE(decodeResume(bytes(9, 0)));
}

TEST_CASE("the input log holds frames 0 to n in order and nothing else") {
  const auto log = frames(150);
  const auto raw = encodeInputLog(log);
  const auto back = decodeInputLog(raw, 150);
  REQUIRE(back);
  REQUIRE(back->size() == 150);
  for (std::size_t f = 0; f < 150; ++f) {
    CHECK((*back)[f].frame == f);
    CHECK((*back)[f].pads == log[f].pads);
  }
  CHECK_FALSE(decodeInputLog(raw, 149));  // more frames than declared
  CHECK_FALSE(decodeInputLog(raw, 151));  // fewer
  // A gap: the second block dropped.
  const auto first = encodeInputLog(std::span(log).first(64));
  const auto third = encodeInputLog(std::span(log).subspan(128));
  auto gap = first;
  gap.insert(gap.end(), third.begin(), third.end());
  CHECK_FALSE(decodeInputLog(gap, 86));
  auto cut = raw;
  cut.pop_back();
  CHECK_FALSE(decodeInputLog(cut, 150));
  CHECK(decodeInputLog({}, 0)->empty());
}

TEST_CASE("the trail holds the hash and party digest of every checkpoint frame before the sync frame") {
  std::vector<std::uint64_t> hashes(200);
  for (std::size_t i = 0; i < hashes.size(); ++i) hashes[i] = i * 31 + 5;
  CHECK(checkpointsBefore(0) == 0);
  CHECK(checkpointsBefore(1) == 1);
  CHECK(checkpointsBefore(180) == 3);
  CHECK(checkpointsBefore(181) == 4);
  const std::map<std::uint64_t, std::uint64_t> digests{{0, 9}, {60, 8}, {180, 7}};
  const auto raw = encodeTrail(hashes, digests, 181);
  REQUIRE(raw.size() == 4 * kTrailEntrySize);
  const auto t = decodeTrail(raw, 181);
  REQUIRE(t);
  CHECK(t->size() == 4);
  CHECK(t->at(120) == TrailEntry{hashes[120], 0});  // no digest recorded: sent as 0
  CHECK(t->at(180) == TrailEntry{hashes[180], 7});
  CHECK_FALSE(decodeTrail(raw, 180));
  auto wrong = raw;
  wrong[kTrailEntrySize] = std::byte{1};  // frame 60 is now 61
  CHECK_FALSE(decodeTrail(wrong, 181));
}

TEST_CASE("a peer refuses a transfer header before its body (ADR 0014 rule 10)") {
  REQUIRE(crypto::initialize());
  const StateIdentity id = identity();
  const TransferBegin state = header();
  CHECK(checkTransfer(state, id, JoinKind::private_room, 0, 1000) == TransferCheck::ok);
  // Rule 6: a public peer never loads a state.
  CHECK(checkTransfer(state, id, JoinKind::public_room, 0, 1000) == TransferCheck::wrong_kind);
  auto other = id;
  other.build_id[0] ^= 1;
  CHECK(checkTransfer(state, other, JoinKind::private_room, 0, 1000) == TransferCheck::wrong_build);
  other = id;
  other.module_sha256[31] ^= 1;  // other bytes under the same build ID (#189)
  CHECK(checkTransfer(state, other, JoinKind::private_room, 0, 1000) == TransferCheck::wrong_build);
  other = id;
  other.platform = 2;
  CHECK(checkTransfer(state, other, JoinKind::private_room, 0, 1000) == TransferCheck::wrong_build);
  other = id;
  other.state_format_version = 4;
  CHECK(checkTransfer(state, other, JoinKind::private_room, 0, 1000) == TransferCheck::wrong_build);
  CHECK(checkTransfer(state, id, JoinKind::private_room, 201, 1000) == TransferCheck::wrong_frame);
  CHECK(checkTransfer(state, id, JoinKind::private_room, 0, 199) == TransferCheck::wrong_frame);
  auto big = state;
  big.raw_size = id.state_raw_cap + 1;
  CHECK(checkTransfer(big, id, JoinKind::private_room, 0, 1000) == TransferCheck::too_large);
  big = state;
  big.compressed_size = kStateCompressedCap + 1;
  CHECK(checkTransfer(big, id, JoinKind::private_room, 0, 1000) == TransferCheck::too_large);

  auto log = header(TransferKind::input_log);
  CHECK(checkTransfer(log, id, JoinKind::public_room, 0, UINT64_MAX) == TransferCheck::ok);
  log.raw_size = kInputLogRawCap + 1;
  CHECK(checkTransfer(log, id, JoinKind::public_room, 0, UINT64_MAX) == TransferCheck::too_large);
  log = header(TransferKind::input_log);
  log.compressed_size = kInputLogCompressedCap + 1;
  CHECK(checkTransfer(log, id, JoinKind::public_room, 0, UINT64_MAX) == TransferCheck::too_large);
  log = header(TransferKind::input_log);
  log.purpose = TransferPurpose::recovery;  // logs are for re-simulation only
  CHECK(checkTransfer(log, id, JoinKind::public_room, 0, UINT64_MAX) == TransferCheck::wrong_kind);

  auto trail = header(TransferKind::trail);  // 4 entries: frames 181-240
  trail.frame = 181;
  CHECK(checkTransfer(trail, id, JoinKind::public_room, 0, UINT64_MAX) == TransferCheck::ok);
  trail.frame = 300;
  CHECK(checkTransfer(trail, id, JoinKind::public_room, 0, UINT64_MAX) == TransferCheck::too_large);
}

TEST_CASE("an incoming transfer takes its chunks in order and checks size and SHA-256") {
  REQUIRE(crypto::initialize());
  IdentityCompressor c;
  const auto raw = bytes(40'000, 9);
  OutgoingTransfer out = makeTransfer(3, TransferKind::state, TransferPurpose::recovery, 10, identity(), raw, c, 3, 3);
  IncomingTransfer in(out.header);
  const auto chunk = [&](std::uint64_t at, std::size_t n) {
    return TransferChunk{3, at, std::span<const std::byte>(*out.data).subspan(static_cast<std::size_t>(at), n)};
  };
  CHECK_FALSE(in.add(chunk(kChunkSize, kChunkSize)));  // out of order
  CHECK(in.add(chunk(0, kChunkSize)));
  CHECK_FALSE(in.add(*decodeTransferChunk(encodeTransferChunk(4, kChunkSize, bytes(10, 0)))));  // another transfer
  CHECK(in.add(chunk(kChunkSize, kChunkSize)));
  CHECK_FALSE(in.complete());
  CHECK_FALSE(in.finish(c));
  CHECK(in.add(chunk(2 * kChunkSize, raw.size() - 2 * kChunkSize)));
  CHECK(in.complete());
  // Past the end.
  CHECK_FALSE(in.add(*decodeTransferChunk(encodeTransferChunk(3, raw.size(), bytes(1, 0)))));
  const auto got = in.finish(c);
  REQUIRE(got);
  CHECK(*got == raw);

  // A body that does not match its SHA-256.
  auto tampered = out.header;
  tampered.sha256[0] ^= 1;
  IncomingTransfer bad(tampered);
  for (std::size_t at = 0; at < raw.size(); at += kChunkSize) {
    REQUIRE(bad.add(chunk(at, std::min(kChunkSize, raw.size() - at))));
  }
  CHECK_FALSE(bad.finish(c));
  // Decompression into exactly the declared raw size.
  CHECK_FALSE(c.decompress(raw, raw.size() + 1));
  CHECK(c.decompress(raw, raw.size()));
}

TEST_CASE("a lost peer leaves the checkpoint set, so comparisons go on without it (#156 A6)") {
  SeatTable seats;
  seats[0] = Seat{SeatKind::human, kHostPeer};
  seats[1] = Seat{SeatKind::human, PeerId{1}};
  seats[2] = Seat{SeatKind::human, PeerId{2}};
  HostCore host(seats, 2);
  CHECK(host.hasPeer(1));
  host.removePeer(2);
  CHECK_FALSE(host.hasPeer(2));
  host.addPeer(2);
  CHECK(host.hasPeer(2));
  host.addPeer(kHostPeer);  // the host is never in the set
  CHECK_FALSE(host.hasPeer(kHostPeer));
  host.addPeer(5);  // nor a peer without seats
  CHECK_FALSE(host.hasPeer(5));
}

TEST_CASE("every transfer's frame is capped at what the trail cap reaches") {
  REQUIRE(crypto::initialize());
  const StateIdentity id = identity();
  CHECK(kMaxTransferFrame == (kTrailRawCap / kTrailEntrySize) * kCheckpointInterval);
  CHECK(kMaxTransferFrame == 2'621'400);
  struct Kind {
    const char* name;
    TransferKind kind;
    TransferPurpose purpose;
    JoinKind self;
  };
  const Kind kinds[] = {
      {"state for recovery", TransferKind::state, TransferPurpose::recovery, JoinKind::private_room},
      {"state for a rejoin", TransferKind::state, TransferPurpose::rejoin, JoinKind::private_room},
      {"input log", TransferKind::input_log, TransferPurpose::rejoin, JoinKind::public_room},
      {"trail", TransferKind::trail, TransferPurpose::rejoin, JoinKind::public_room},
  };
  for (const Kind& k : kinds) {
    CAPTURE(k.name);
    TransferBegin h = header(k.kind);
    h.purpose = k.purpose;
    for (const std::uint64_t frame : {kMaxTransferFrame, kMaxTransferFrame + 1, std::uint64_t{UINT64_MAX}}) {
      CAPTURE(frame);
      h.frame = frame;
      // A trail's size follows its frame; at the cap it is 43,690 entries, within 1 MiB.
      if (k.kind == TransferKind::trail && frame == kMaxTransferFrame) h.raw_size = 43'690 * kTrailEntrySize;
      const TransferCheck got = checkTransfer(h, id, k.self, 0, UINT64_MAX);
      CHECK(got == (frame == kMaxTransferFrame ? TransferCheck::ok : TransferCheck::wrong_frame));
    }
  }
  CHECK(43'690 * kTrailEntrySize <= kTrailRawCap);
}
