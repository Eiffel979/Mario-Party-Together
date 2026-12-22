#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/input_sender.h"
#include "mpt/net/lockstep/messages.h"

using namespace mpt;
using namespace mpt::net::lockstep;

namespace {

PadState pad(std::uint32_t seed) {
  PadState p;
  p.connected = 1;
  p.buttons = seed * 2654435761u;
  p.stick_x = static_cast<std::int16_t>(static_cast<std::int32_t>(seed * 37) - 32768);
  p.stick_y = -32768;  // the edge value must survive the wire unchanged
  p.c_stick_x = 32767;
  p.trigger_l = static_cast<std::uint8_t>(seed);
  p.trigger_r = 255;
  p.accel = {1, -2, 3};
  p.gyro = {-4, 5, -6};
  p.pointer_x = -32768;
  p.pointer_y = static_cast<std::int16_t>(seed);
  return p;
}

Pads pads(std::uint32_t seed, std::uint8_t mask = kAllSeats) {
  Pads out{};
  for (std::size_t s = 0; s < kMaxPlayers; ++s) {
    if ((mask >> s) & 1u) out[s] = pad(seed * 4 + static_cast<std::uint32_t>(s));
  }
  return out;
}

SeatTable fourHumans() {
  SeatTable t;
  for (std::size_t s = 0; s < kMaxPlayers; ++s) t[s] = Seat{SeatKind::human, static_cast<PeerId>(s)};
  return t;
}

InputBlock block(std::uint64_t first, std::uint8_t mask, const std::vector<Pads>& frames) {
  InputBlock b;
  b.first_frame = first;
  b.seat_mask = mask;
  b.frames = frames;
  return b;
}

}  // namespace

TEST_CASE("input blocks round-trip and send repeated pads as one byte") {
  std::vector<Pads> frames{pads(1), pads(1), pads(2), pads(2), pads(3)};
  frames[1][2] = pad(99);  // one seat changes alone
  std::vector<std::byte> body;
  encodeBlock(500, kAllSeats, frames, body);
  CHECK(body.size() == blockSize(kAllSeats, frames));
  // First frame full (4 x 33), then 3 + 1 changed seats... counted exactly by blockSize.
  CHECK(body.size() < kBlockHeaderSize + frames.size() * kMaxPlayers * (1 + kPadWireSize));
  const auto b = decodeBlock(body);
  REQUIRE(b);
  CHECK(b->first_frame == 500);
  CHECK(b->seat_mask == kAllSeats);
  CHECK(b->frames == frames);

  SUBCASE("a partial seat mask carries only those seats") {
    std::vector<std::byte> one;
    const std::vector<Pads> f{pads(7, 0b0100)};
    encodeBlock(3, 0b0100, f, one);
    CHECK(one.size() == kBlockHeaderSize + 1 + kPadWireSize);
    const auto d = decodeBlock(one);
    REQUIRE(d);
    CHECK(d->frames[0][2] == pad(7 * 4 + 2));
    CHECK(d->frames[0][0] == PadState{});
  }
}

TEST_CASE("malformed input blocks are refused") {
  std::vector<std::byte> good;
  encodeBlock(10, 0b0011, std::vector<Pads>{pads(1), pads(1)}, good);
  REQUIRE(decodeBlock(good));

  auto with = [&](std::size_t at, std::uint8_t v) {
    auto b = good;
    b[at] = std::byte{v};
    return decodeBlock(b);
  };
  CHECK_FALSE(with(8, 0));    // frame count 0
  CHECK_FALSE(with(8, 65));   // frame count over 64
  CHECK_FALSE(with(9, 0));    // empty seat mask
  CHECK_FALSE(with(9, 0x10)); // a seat past kMaxPlayers
  CHECK_FALSE(with(10, 0));   // the first frame as a delta
  CHECK_FALSE(with(10, 2));   // an unknown marker
  auto truncated = good;
  truncated.pop_back();
  CHECK_FALSE(decodeBlock(truncated));
  auto extra = good;
  extra.push_back(std::byte{0});
  CHECK_FALSE(decodeBlock(extra));
  // A full pad equal to the seat's pad in the frame before (it must be a repeat byte): the
  // fuzz replay found the decoder accepting it while the encoder writes it 32 bytes shorter.
  {
    std::vector<std::byte> body;
    encodeBlock(10, 0b0001, std::vector<Pads>{pads(1)}, body);  // frame 0, seat 0 in full
    const std::vector<std::byte> seat0(body.begin() + static_cast<std::ptrdiff_t>(kBlockHeaderSize), body.end());
    body[8] = std::byte{2};                                      // two frames
    body.insert(body.end(), seat0.begin(), seat0.end());         // frame 1: marker 1 + the same pad
    CHECK_FALSE(decodeBlock(body));
    auto changed = body;
    changed.back() ^= std::byte{1};  // the same layout with a pad that differs is fine
    CHECK(decodeBlock(changed));
  }
  // A range that would wrap past the last frame number.
  std::vector<std::byte> wrap;
  encodeBlock(UINT64_MAX - 1, 0b0001, std::vector<Pads>{pads(1), pads(2)}, wrap);
  CHECK_FALSE(decodeBlock(wrap));
}

TEST_CASE("small lockstep messages round-trip and refuse wrong sizes") {
  const FrameHash c{120, 0xDEADBEEFCAFEF00DULL};
  const auto cb = encodeFrameHash(c);
  REQUIRE(decodeFrameHash(cb));
  CHECK(decodeFrameHash(cb)->hash == c.hash);
  CHECK_FALSE(decodeFrameHash(std::span(cb).first(15)));
  const SetInputDelay d{9, 777};
  const auto db = encodeSetInputDelay(d);
  REQUIRE(decodeSetInputDelay(db));
  CHECK(decodeSetInputDelay(db)->effective_frame == 777);
  CHECK_FALSE(decodeSetInputDelay(std::span(db).first(8)));
}

TEST_CASE("pause and end round-trip and refuse unknown reasons, seats and sizes") {
  const auto p = decodePause(encodePause(Pause{PauseReason::peer_lost, 0b1010, 12345}));
  REQUIRE(p);
  CHECK(p->seat_mask == 0b1010);  // one peer may hold two seats
  CHECK(p->frame == 12345);
  auto bad = encodePause(Pause{PauseReason::peer_lost, 0b0001, 1});
  bad[0] = std::byte{2};  // an unknown reason
  CHECK_FALSE(decodePause(bad));
  bad = encodePause(Pause{PauseReason::peer_lost, 0b0001, 1});
  bad[1] = std::byte{0};  // no seat
  CHECK_FALSE(decodePause(bad));
  bad[1] = std::byte{1u << kMaxPlayers};  // a seat past the table
  CHECK_FALSE(decodePause(bad));
  bad[1] = std::byte{1};
  bad.push_back(std::byte{0});
  CHECK_FALSE(decodePause(bad));

  for (auto r : {EndWireReason::host_ended, EndWireReason::desync, EndWireReason::halted}) {
    const auto e = decodeEnd(encodeEnd(End{r, 77}));
    REQUIRE(e);
    CHECK(e->reason == r);
    CHECK(e->frame == 77);
  }
  for (std::uint8_t r : {std::uint8_t{0}, std::uint8_t{4}, std::uint8_t{255}}) {
    auto b = encodeEnd(End{EndWireReason::host_ended, 1});
    b[0] = std::byte{r};
    CHECK_FALSE(decodeEnd(b));
  }
  CHECK_FALSE(decodeEnd(std::vector<std::byte>(8)));
}

TEST_CASE("the input sender starts at the oldest unacknowledged frame and adds a block ending at the newest") {
  InputSender sender(kAllSeats, 0);
  for (std::uint32_t f = 0; f < 30; ++f) sender.set(f, pads(f));  // every pad changes every frame
  const std::size_t max_body = 1151;
  auto blocks = sender.build(max_body);
  REQUIRE(blocks.size() == 2);
  const auto first = decodeBlock(blocks[0].body);
  const auto second = decodeBlock(blocks[1].body);
  REQUIRE(first);
  REQUIRE(second);
  CHECK(first->first_frame == 0);
  CHECK(blocks[0].body.size() <= max_body);
  CHECK(blocks[1].body.size() <= max_body);
  CHECK(first->frames.size() == 8);  // (1151 - 10) / (4 x 33)
  CHECK(second->first_frame + second->frames.size() == 30);
  CHECK(second->frames.size() == 8);

  // Acking the second block alone does not move the oldest frame; acking the first does, and
  // the frames between stay until they are acknowledged too.
  sender.onAcked(blocks[1].tag);
  CHECK(sender.oldestUnacked() == 0);
  sender.onAcked(blocks[0].tag);
  CHECK(sender.oldestUnacked() == 8);
  blocks = sender.build(max_body);
  REQUIRE(blocks.size() == 2);
  CHECK(decodeBlock(blocks[0].body)->first_frame == 8);
  // Acking everything up to frame 21 joins with the earlier ack of 22..29.
  sender.onAcked(InputSender::makeTag(8, 14));
  CHECK(sender.oldestUnacked() == 30);
  CHECK(sender.build(max_body).empty());
  sender.onAcked(InputSender::makeTag(1000, 4));  // not ours: ignored
  CHECK(sender.oldestUnacked() == 30);
}

TEST_CASE("the input sender sends only frames held without a gap, and keeps the first pads of a frame") {
  InputSender sender(0b0001, 5);
  sender.set(5, pads(1, 1));
  sender.set(7, pads(3, 1));
  auto blocks = sender.build(1151);
  REQUIRE(blocks.size() == 1);
  CHECK(decodeBlock(blocks[0].body)->frames.size() == 1);
  sender.set(6, pads(2, 1));
  sender.set(6, pads(9, 1));  // a second sample for a frame (delay grew): the first stays
  blocks = sender.build(1151);
  REQUIRE(blocks.size() == 1);
  const auto b = decodeBlock(blocks[0].body);
  REQUIRE(b->frames.size() == 3);
  CHECK(b->frames[1][0] == pad(2 * 4));
  sender.set(2, pads(4, 1));  // before the first frame: ignored
  CHECK(sender.oldestUnacked() == 5);
}

TEST_CASE("the delay schedule maps samples to frames, repeating or dropping at a change") {
  DelaySchedule s(3);
  CHECK(s.targetsOf(10) == std::vector<std::uint64_t>{13});
  SUBCASE("growing from 3 to 5 at frame 100 applies two samples twice") {
    s.change(5, 100);
    std::vector<std::uint64_t> covered;
    for (std::uint64_t t = 90; t < 100; ++t) {
      for (auto f : s.targetsOf(t)) covered.push_back(f);
    }
    CHECK(s.targetsOf(95) == std::vector<std::uint64_t>{98, 100});
    CHECK(s.targetsOf(96) == std::vector<std::uint64_t>{99, 101});
    CHECK(s.targetsOf(97) == std::vector<std::uint64_t>{102});
    // Every frame from 93 to 104 is covered exactly once.
    std::sort(covered.begin(), covered.end());
    for (std::size_t i = 1; i < covered.size(); ++i) CHECK(covered[i] == covered[i - 1] + 1);
    CHECK(s.delayFor(99) == 3);
    CHECK(s.delayFor(100) == 5);
  }
  SUBCASE("shrinking from 5 to 3 at frame 100 drops two samples") {
    DelaySchedule g(5);
    g.change(3, 100);
    CHECK(g.targetsOf(94) == std::vector<std::uint64_t>{99});
    CHECK(g.targetsOf(95).empty());
    CHECK(g.targetsOf(96).empty());
    CHECK(g.targetsOf(97) == std::vector<std::uint64_t>{100});
  }
}

TEST_CASE("the delay schedule holds changes in order and retires them once in force (qa A1)") {
  DelaySchedule s(2);
  REQUIRE(s.change(15, 100));
  REQUIRE(s.change(2, 200));  // a peer behind the host can hold both
  CHECK_FALSE(s.change(9, 200));  // out of order
  CHECK_FALSE(s.change(9, 150));
  CHECK(s.current() == 2);
  CHECK(s.delayFor(99) == 2);
  CHECK(s.delayFor(100) == 15);
  CHECK(s.delayFor(199) == 15);
  CHECK(s.delayFor(200) == 2);
  // Every frame takes exactly one sample, and every sample goes to frames in order.
  std::vector<std::uint64_t> covered;
  for (std::uint64_t t = 0; t < 300; ++t) {
    for (auto f : s.targetsOf(t)) covered.push_back(f);
  }
  std::sort(covered.begin(), covered.end());
  CHECK(covered.front() == 2);
  for (std::size_t i = 1; i < covered.size(); ++i) CHECK(covered[i] == covered[i - 1] + 1);
  s.retire(150);
  CHECK(s.pending());
  CHECK(s.delayFor(150) == 15);
  CHECK(s.delayFor(200) == 2);
  s.retire(200);
  CHECK_FALSE(s.pending());
  CHECK(s.delayFor(200) == 2);
}

TEST_CASE("the host confirms a frame only when every human seat's pads are there") {
  const SeatTable seats = fourHumans();
  HostCore host(seats, 2);
  // Frames 0 and 1 come before any sample can exist: idle pads, no waiting.
  auto f0 = host.confirmable();
  REQUIRE(f0);
  CHECK(f0->pads[0] == humanIdlePad());
  host.confirm();
  host.confirm();
  CHECK(host.nextFrame() == 2);
  CHECK_FALSE(host.confirmable());
  host.onLocalSample(0, pads(1));  // host's seat 0, for frame 2
  CHECK(host.onPeerInputs(1, block(2, 0b0010, {pads(1)})) == HostCore::InputResult::ok);
  CHECK(host.onPeerInputs(2, block(2, 0b0100, {pads(1)})) == HostCore::InputResult::ok);
  CHECK_FALSE(host.confirmable());
  CHECK(host.onPeerInputs(3, block(2, 0b1000, {pads(1)})) == HostCore::InputResult::ok);
  auto f2 = host.confirmable();
  REQUIRE(f2);
  CHECK(f2->frame == 2);
  CHECK(f2->pads == pads(1));
  host.confirm();

  SUBCASE("a peer may not send pads for a seat it does not play") {
    CHECK(host.onPeerInputs(1, block(3, 0b0100, {pads(2)})) == HostCore::InputResult::malformed);
    CHECK(host.onPeerInputs(0, block(3, 0b0001, {pads(2)})) == HostCore::InputResult::malformed);
  }
  SUBCASE("pads outside the window and repeats are dropped") {
    CHECK(host.onPeerInputs(1, block(1, 0b0010, {pads(5)})) == HostCore::InputResult::ok);  // confirmed already
    CHECK(host.onPeerInputs(1, block(3 + 2 + 64 + 1, 0b0010, {pads(5)})) == HostCore::InputResult::ok);
    CHECK(host.onPeerInputs(1, block(3, 0b0010, {pads(6)})) == HostCore::InputResult::ok);
    CHECK(host.onPeerInputs(1, block(3, 0b0010, {pads(7)})) == HostCore::InputResult::ok);  // repeat: first stays
    host.onLocalSample(1, pads(6));
    host.onPeerInputs(2, block(3, 0b0100, {pads(6)}));
    host.onPeerInputs(3, block(3, 0b1000, {pads(6)}));
    auto f3 = host.confirmable();
    REQUIRE(f3);
    CHECK(f3->pads[1] == pads(6)[1]);
  }
}

TEST_CASE("CPU and empty seats get the offline shell's pads and never hold a frame") {
  SeatTable seats;
  seats[0] = Seat{SeatKind::human, kHostPeer};
  seats[1] = Seat{SeatKind::cpu, kHostPeer};
  seats[2] = Seat{SeatKind::empty, kHostPeer};
  seats[3] = Seat{SeatKind::human, 1};
  HostCore host(seats, 2);
  host.confirm();
  host.confirm();
  host.onLocalSample(0, pads(1));
  host.onPeerInputs(1, block(2, 0b1000, {pads(1)}));
  auto f = host.confirmable();
  REQUIRE(f);
  CHECK(f->pads[1] == PadState{});
  CHECK(f->pads[2] == PadState{});
  CHECK(f->pads[1].connected == 0);
}

TEST_CASE("missing checkpoints hold the host 120 frames past them, and mismatches are desyncs") {
  SeatTable seats;
  seats[0] = Seat{SeatKind::human, kHostPeer};
  seats[1] = Seat{SeatKind::human, 1};
  HostCore host(seats, 2);
  auto feed = [&](std::uint64_t upto) {
    while (host.nextFrame() < upto) {
      const std::uint64_t f = host.nextFrame();
      host.onLocalSample(f, pads(1, 0b0001));
      host.onPeerInputs(1, block(f + 2, 0b0010, {pads(1, 0b0010)}));
      if (!host.confirmable()) return;
      host.confirm();
      if (f % kCheckpointInterval == 0) host.onLocalCheckpoint(FrameHash{f, f * 3});
    }
  };
  feed(500);
  // The peer never reported frame 0: the host stops 120 frames past it.
  CHECK(host.nextFrame() == kCheckpointHoldFrames + 1);
  CHECK(host.oldestIncompleteCheckpoint() == std::uint64_t{0});
  CHECK_FALSE(host.onPeerCheckpoint(1, FrameHash{0, 0}));  // matches
  feed(500);
  CHECK(host.nextFrame() == 60 + kCheckpointHoldFrames + 1);
  CHECK_FALSE(host.onPeerCheckpoint(1, FrameHash{60, 180}));
  CHECK_FALSE(host.onPeerCheckpoint(1, FrameHash{120, 360}));
  const auto d = host.onPeerCheckpoint(1, FrameHash{180, 1});  // differs from the host's 540
  REQUIRE(d);
  CHECK(d->frame == 180);
  CHECK(d->hash == 540);
  CHECK_FALSE(host.onPeerCheckpoint(1, FrameHash{180, 2}));  // reported once
  CHECK_FALSE(host.onPeerCheckpoint(7, FrameHash{240, 2}));  // not a peer of this session
}

TEST_CASE("delay changes are checked against 2-15 and land at least D + 30 frames ahead") {
  HostCore host(fourHumans(), 4);
  CHECK_FALSE(host.changeDelay(1));
  CHECK_FALSE(host.changeDelay(16));
  const auto m = host.changeDelay(8);
  REQUIRE(m);
  CHECK(m->effective_frame == host.nextFrame() + 4 + kDelayChangeLead);
  PeerCore peer(fourHumans(), 1, 4);
  CHECK(peer.onSetInputDelay(*m));
  CHECK(peer.schedule().delayFor(m->effective_frame) == 8);
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{1, 100}));
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{16, 100}));
  // qa A1: one change at a time on the host, until it is in force.
  CHECK_FALSE(host.changeDelay(3));
}

TEST_CASE("the host holds a delay change's first moved frame until every peer has it (#156 A2)") {
  SeatTable seats;  // only the host plays, so nothing else holds frames back
  seats[0] = Seat{SeatKind::human, kHostPeer};
  HostCore host(seats, 2);
  auto run = [&](std::uint64_t upto) {
    while (host.nextFrame() < upto) {
      host.onLocalSample(host.nextFrame(), Pads{});
      if (!host.confirmable()) return;
      const std::uint64_t f = host.nextFrame();
      host.confirm();
      if (f % kCheckpointInterval == 0) (void)host.onLocalCheckpoint(FrameHash{f, 0});
    }
  };
  run(10);
  const auto m = host.changeDelay(9);
  REQUIRE(m);
  host.awaitDelayAcks(*m, {kHostPeer, 1, 2});
  const std::uint64_t gate = m->effective_frame - 9;
  REQUIRE(host.delayGate() == gate);
  run(200);
  CHECK(host.nextFrame() == gate);
  host.onDelayAck(1);
  run(200);
  CHECK(host.nextFrame() == gate);
  host.removePeer(2);  // a lost peer holds nothing back
  CHECK_FALSE(host.delayGate());
  run(200);
  CHECK(host.nextFrame() == 200);
  // With no peers to wait on there is no gate.
  const auto m2 = host.changeDelay(4);
  REQUIRE(m2);
  host.awaitDelayAcks(*m2, {});
  CHECK_FALSE(host.delayGate());
}

TEST_CASE("a shrinking delay holds the host from E - D_old, and the old delay is the schedule's (#167 B2)") {
  SeatTable seats;
  seats[0] = Seat{SeatKind::human, kHostPeer};
  HostCore host(seats, 15);
  auto run = [&](std::uint64_t upto) {
    while (host.nextFrame() < upto) {
      host.onLocalSample(host.nextFrame(), Pads{});
      if (!host.confirmable()) return;
      const std::uint64_t f = host.nextFrame();
      host.confirm();
      if (f % kCheckpointInterval == 0) (void)host.onLocalCheckpoint(FrameHash{f, 0});
    }
  };
  // One change, gated at E - max(D_old, D_new), then in force for every frame still to come.
  auto change = [&](std::uint8_t to, std::uint8_t expected_old) {
    CAPTURE(static_cast<int>(to));
    const auto m = host.changeDelay(to);
    REQUIRE(m);
    host.awaitDelayAcks(*m, {kHostPeer, 1});
    const std::uint64_t gate = m->effective_frame - std::max(expected_old, to);
    REQUIRE(host.delayGate() == gate);
    run(m->effective_frame + 100);
    CHECK(host.nextFrame() == gate);  // held until peer 1 has it
    host.onDelayAck(1);
    CHECK_FALSE(host.delayGate());
    run(m->effective_frame + 100);
    CHECK(host.nextFrame() == m->effective_frame + 100);
  };
  run(10);
  change(2, 15);   // 15 -> 2: from E - 15 on, not E - 2
  change(13, 2);   // two changes in a row: the old delay is the first change's
  change(2, 13);
  change(15, 2);
  change(13, 15);  // 15 -> 13
}

TEST_CASE("a peer refuses a delay change that is too early or out of order (qa A2)") {
  PeerCore peer(fourHumans(), 1, 4);
  // Shrinking: samples for frames before nextFrame() + D have gone out already.
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{3, 3}));
  CHECK(peer.onSetInputDelay(SetInputDelay{3, 4}));
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{2, 4}));   // not after the pending change
  // Growing: the new D counts, in order or not.
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{9, 8}));   // in order, but before 0 + 9
  CHECK(peer.onSetInputDelay(SetInputDelay{9, 9}));
  CHECK(peer.schedule().current() == 9);
}

TEST_CASE("a peer refuses a growing delay that leaves frames without its sample (qa A2 probe)") {
  PeerCore peer(fourHumans(), 1, 2);
  for (std::uint64_t f = 0; f < 40; ++f) {
    peer.onConfirmed(block(f, kAllSeats, {pads(static_cast<std::uint32_t>(f))}));
    peer.stepped();
  }
  REQUIRE(peer.nextFrame() == 40);
  // From D=2 at next=40, frames 45-54 would take samples from local frames 30-39, gone already.
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{15, 45}));
  CHECK_FALSE(peer.onSetInputDelay(SetInputDelay{15, 54}));
  CHECK(peer.onSetInputDelay(SetInputDelay{15, 55}));
  // What an honest host sends: next + D_old + 30.
  PeerCore honest(fourHumans(), 1, 2);
  CHECK(honest.onSetInputDelay(SetInputDelay{15, 0 + 2 + kDelayChangeLead}));
}

TEST_CASE("the peer core steps confirmed frames in order and ignores old or far ones") {
  PeerCore peer(fourHumans(), 2, 3);
  CHECK(peer.seatMask() == 0b0100);
  CHECK_FALSE(peer.next());
  peer.onConfirmed(block(1, kAllSeats, {pads(1), pads(2)}));
  CHECK_FALSE(peer.next());  // frame 0 is missing
  peer.onConfirmed(block(0, kAllSeats, {pads(0)}));
  REQUIRE(peer.next());
  CHECK(peer.next()->pads == pads(0));
  peer.stepped();
  peer.stepped();
  peer.onConfirmed(block(0, kAllSeats, {pads(9)}));      // stepped already
  peer.onConfirmed(block(2, 0b0001, {pads(9, 0b0001)}));  // not every seat: ignored
  REQUIRE(peer.next());
  CHECK(peer.next()->pads == pads(2));
  peer.onConfirmed(block(100'000, kAllSeats, {pads(3)}));  // far ahead
  CHECK(peer.heldFrames() == 1);
}
