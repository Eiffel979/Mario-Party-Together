// Fuzz target for the netplay wire parser (ADR 0015 §2, P2-31): datagram classification and
// parsing, the message stream inside a data packet, fragment reassembly, the replay window, and
// the reliable layer that consumes decrypted payloads.
// Everything here runs on bytes from the network before or right after decryption, so it must
// never crash, read out of bounds or grow without bound, whatever the input.
//
// Built two ways (see net/CMakeLists.txt): with -fsanitize=fuzzer as a libFuzzer target
// (MPT_NET_LIBFUZZER=ON, clang), and always as mpt_net_fuzz_replay, which runs the same entry
// point over a seeded set of mutated inputs and any corpus files given on the command line.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <span>
#include <vector>

#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/messages.h"
#include "mpt/net/reliable.h"
#include "mpt/net/wire/messages.h"
#include "mpt/net/wire/packet.h"

// Set by mpt_net_fuzz_replay to the index of the mutation being run (UINT64_MAX for seeds and
// corpus files), so a failed check names the case that broke it.
std::uint64_t g_mpt_fuzz_case = UINT64_MAX;

namespace {

using namespace mpt::net::wire;

std::span<const std::uint8_t> g_input;  // the input being run, printed when a check fails

[[noreturn]] void violated(const std::source_location& where) {
  std::fprintf(stderr, "fuzz check failed: %s:%u in %s\n", where.file_name(), static_cast<unsigned>(where.line()),
               where.function_name());
  if (g_mpt_fuzz_case != UINT64_MAX) {
    std::fprintf(stderr, "mutation index: %llu\n", static_cast<unsigned long long>(g_mpt_fuzz_case));
  }
  std::fprintf(stderr, "input (%zu bytes):", g_input.size());
  for (std::size_t i = 0; i < g_input.size(); ++i) std::fprintf(stderr, "%s%02x", i % 32 == 0 ? "\n  " : " ", g_input[i]);
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
  std::abort();
}
void require(bool ok, const std::source_location where = std::source_location::current()) {
  if (!ok) violated(where);
}

void fuzzDatagram(std::span<const std::byte> in) {
  const DatagramKind kind = classifyDatagram(in);
  const auto parsed = parseDatagram(in);
  if (!parsed) return;
  require(kind == DatagramKind::ours);
  require(in.size() <= kMaxDatagram);
  require(parsed->header_bytes.size() == kOuterHeaderSize);
  require(parsed->header_bytes.size() + parsed->body.size() == in.size());
  // The header writes back to the same bytes.
  std::vector<std::byte> again;
  writeOuterHeader(parsed->header, again);
  require(again.size() == kOuterHeaderSize);
  for (std::size_t i = 0; i < kOuterHeaderSize; ++i) require(again[i] == in[i]);
}

void fuzzStream(std::span<const std::byte> in, std::uint64_t now_us) {
  MessageStreamReader reader(in);
  Reassembler reassembler;
  std::size_t messages = 0;
  MessageView m;
  for (;;) {
    const auto next = reader.next(m);
    if (next != MessageStreamReader::Next::message) break;
    require(reader.prefix().has_value());
    require(m.body.size() <= in.size());
    // Every message the reader accepts re-encodes to a stream the reader accepts again.
    MessageStreamWriter writer(*reader.prefix());
    if (writer.add(m)) {
      MessageStreamReader again(writer.payload());
      MessageView m2;
      require(again.next(m2) == MessageStreamReader::Next::message);
      require(m2.type == m.type && m2.flags == m.flags && m2.body.size() == m.body.size());
    }
    if (m.fragment()) {
      Reassembler::Complete done;
      const auto r = reassembler.add(m, now_us, done);
      require(reassembler.inProgress() <= Reassembler::kMaxConcurrent);
      if (r == Reassembler::Result::complete) require(done.body.size() <= Reassembler::kMaxMessage);
      if (r == Reassembler::Result::malformed) break;
    }
    now_us += 1000;
    require(++messages <= in.size());  // each message consumes at least one byte
  }
  reassembler.timedOut(now_us + Reassembler::kTimeoutUs);
  require(reassembler.inProgress() == 0);
}

void fuzzReplay(std::span<const std::byte> in) {
  ReplayWindow window;
  for (std::size_t i = 0; i + 8 <= in.size(); i += 8) {
    std::uint64_t seq = 0;
    for (std::size_t b = 0; b < 8; ++b) seq |= std::to_integer<std::uint64_t>(in[i + b]) << (8 * b);
    seq >>= std::to_integer<unsigned>(in[i]) & 0x3Fu;  // mostly small, nearby numbers
    if (window.fresh(seq)) {
      window.accept(seq);
      require(!window.fresh(seq));
    }
  }
}

// The input as decrypted payloads from a peer: whole, then its second half, then its first.
void fuzzReliable(std::span<const std::byte> in) {
  mpt::net::ReliableLink link(0);
  // Let the link send a few packets first so acks for seqs 1..3 are legal.
  const std::byte app[4] = {};
  link.sendReliable(0x0201, app);
  (void)link.flush(0, 1);
  (void)link.flush(300'000, 2);
  (void)link.flush(600'000, 3);
  const std::span<const std::byte> parts[3] = {in, in.subspan(in.size() / 2), in.first(in.size() / 2)};
  std::uint64_t now = 1'000'000;
  for (std::uint64_t i = 0; i < 3; ++i) {
    link.onPacket(i + 1, parts[i], now);
    now += 20'000;
    (void)link.flush(now, 4 + i);
    for (const auto& d : link.takeDelivered()) require(d.body.size() <= mpt::net::ReliableLink::kMaxMessage);
  }
  link.update(now + 11'000'000);
  require(link.closed());  // silent for over 10 s
  require(link.queuedBytes() == 0);
}

// The input as a lockstep message body: an InputBlock re-encodes to the same bytes, and the host
// core takes it without growing past its window.
void fuzzLockstep(std::span<const std::byte> in) {
  namespace ls = mpt::net::lockstep;
  if (const auto block = ls::decodeBlock(in)) {
    std::vector<std::byte> again;
    ls::encodeBlock(block->first_frame, block->seat_mask, block->frames, again);
    require(again.size() == in.size());
    for (std::size_t i = 0; i < in.size(); ++i) require(again[i] == in[i]);
    ls::SeatTable seats;
    for (std::size_t s = 0; s < mpt::kMaxPlayers; ++s) seats[s] = ls::Seat{ls::SeatKind::human, static_cast<ls::PeerId>(s)};
    ls::HostCore host(seats, 2);
    for (ls::PeerId p = 0; p < mpt::kMaxPlayers; ++p) (void)host.onPeerInputs(p, *block);
    (void)host.confirmable();
    ls::PeerCore peer(seats, 1, 2);
    peer.onConfirmed(*block);
    require(peer.heldFrames() <= ls::kMaxBlockFrames);
  }
  (void)ls::decodeFrameHash(in);
  (void)ls::decodeSetInputDelay(in);
  if (const auto p = ls::decodePause(in)) {
    const auto again = ls::encodePause(*p);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
  if (const auto e = ls::decodeEnd(in)) {
    const auto again = ls::encodeEnd(*e);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  g_input = std::span(data, size);
  const std::span<const std::byte> in(reinterpret_cast<const std::byte*>(data), size);
  fuzzDatagram(in);
  fuzzStream(in, size);
  // The same bytes as the inside of a data packet behind an outer header.
  if (size > kOuterHeaderSize) fuzzStream(in.subspan(kOuterHeaderSize), 0);
  fuzzReplay(in);
  fuzzReliable(in);
  fuzzLockstep(in);
  return 0;
}
