// ZstdCompressor (ADR 0014 rule 10): round trips, and every frame the receiver must refuse.

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#define ZSTD_STATIC_LINKING_ONLY  // ZSTD_getFrameHeader, to check a test frame; tests only
#include <zstd.h>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/lockstep/transfer.h"
#include "mpt/net/lockstep/zstd_compressor.h"

using namespace mpt::net;
using namespace mpt::net::lockstep;

namespace {

using Bytes = std::vector<std::byte>;

// Compressible: long runs with a slow pattern, like a save state's arenas.
Bytes patterned(std::size_t n) {
  Bytes out(n);
  for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<std::byte>((i / 512) % 7 == 0 ? (i * 31) & 0xFF : (i / 4096) & 0xFF);
  return out;
}

// Incompressible: a fixed xorshift stream.
Bytes noise(std::size_t n, std::uint64_t seed) {
  Bytes out(n);
  std::uint64_t x = seed | 1;
  for (auto& b : out) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    b = static_cast<std::byte>(x & 0xFF);
  }
  return out;
}

// A frame made with zstd directly, so a test can leave out what ZstdCompressor always writes.
Bytes frameWith(const Bytes& raw, bool content_size, bool checksum) {
  ZSTD_CCtx* c = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 3);
  ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, content_size ? 1 : 0);
  ZSTD_CCtx_setParameter(c, ZSTD_c_checksumFlag, checksum ? 1 : 0);
  Bytes out(ZSTD_compressBound(raw.size()));
  const std::size_t n = ZSTD_compress2(c, out.data(), out.size(), raw.data(), raw.size());
  ZSTD_freeCCtx(c);
  REQUIRE_FALSE(ZSTD_isError(n));
  out.resize(n);
  return out;
}

// A streamed frame: fed in two parts, so zstd does not know the total and writes no content size.
Bytes streamedFrame(const Bytes& raw) {
  ZSTD_CCtx* c = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 3);
  Bytes out(ZSTD_compressBound(raw.size()) + 64);
  ZSTD_outBuffer o{out.data(), out.size(), 0};
  ZSTD_inBuffer first{raw.data(), raw.size() / 2, 0};
  while (first.pos < first.size) REQUIRE_FALSE(ZSTD_isError(ZSTD_compressStream2(c, &o, &first, ZSTD_e_continue)));
  ZSTD_inBuffer rest{raw.data() + raw.size() / 2, raw.size() - raw.size() / 2, 0};
  std::size_t left = 0;
  do {
    left = ZSTD_compressStream2(c, &o, &rest, ZSTD_e_end);
    REQUIRE_FALSE(ZSTD_isError(left));
  } while (left != 0);
  ZSTD_freeCCtx(c);
  out.resize(o.pos);
  return out;
}

}  // namespace

TEST_CASE("zstd round-trips at level 3 with the content size written") {
  ZstdCompressor z;
  for (const Bytes& raw : {Bytes{}, Bytes(1, std::byte{0x42}), patterned(100'000), noise(70'000, 5), patterned(3 << 20)}) {
    CAPTURE(raw.size());
    const Bytes c = z.compress(raw);
    REQUIRE_FALSE(c.empty());
    CHECK(ZSTD_getFrameContentSize(c.data(), c.size()) == raw.size());
    const auto back = z.decompress(c, raw.size());
    REQUIRE(back);
    CHECK(*back == raw);
  }
  // Compressible input shrinks; the level is 3, so the frame matches zstd's own at level 3.
  const Bytes raw = patterned(1 << 20);
  const Bytes c = z.compress(raw);
  CHECK(c.size() < raw.size() / 4);
  CHECK(c == frameWith(raw, true, true));
  // The same input always gives the same frame, and the contexts are reused safely.
  CHECK(z.compress(raw) == c);
}

TEST_CASE("zstd refuses truncated, corrupted and padded frames") {
  ZstdCompressor z;
  const Bytes raw = patterned(200'000);
  const Bytes c = z.compress(raw);
  for (std::size_t cut : {std::size_t{1}, std::size_t{4}, c.size() / 2, c.size() - 4}) {
    CAPTURE(cut);
    CHECK_FALSE(z.decompress(Bytes(c.begin(), c.end() - static_cast<std::ptrdiff_t>(cut)), raw.size()));
  }
  CHECK_FALSE(z.decompress({}, 0));
  CHECK_FALSE(z.decompress(Bytes(3, std::byte{0}), 0));
  // A flipped bit anywhere in the body: a block error or the checksum catches it.
  for (std::size_t at : {std::size_t{20}, c.size() / 3, c.size() / 2, c.size() - 2}) {
    CAPTURE(at);
    Bytes bad = c;
    bad[at] ^= std::byte{0x10};
    CHECK_FALSE(z.decompress(bad, raw.size()));
  }
  // A wrong magic number.
  Bytes magic = c;
  magic[0] ^= std::byte{1};
  CHECK_FALSE(z.decompress(magic, raw.size()));
  // Anything after the frame: a byte, or a second whole frame.
  Bytes padded = c;
  padded.push_back(std::byte{0});
  CHECK_FALSE(z.decompress(padded, raw.size()));
  Bytes two = c;
  two.insert(two.end(), c.begin(), c.end());
  CHECK_FALSE(z.decompress(two, raw.size()));
  CHECK_FALSE(z.decompress(two, raw.size() * 2));
  // A skippable frame carries no content.
  Bytes skippable = {std::byte{0x50}, std::byte{0x2A}, std::byte{0x4D}, std::byte{0x18},
                     std::byte{4},    std::byte{0},    std::byte{0},    std::byte{0},
                     std::byte{1},    std::byte{2},    std::byte{3},    std::byte{4}};
  CHECK_FALSE(z.decompress(skippable, 0));
  // A valid frame followed by a frame that adds nothing: zstd itself would decode both into
  // exactly raw_size bytes, so only the one-frame rule refuses them.
  Bytes then_skippable = c;
  then_skippable.insert(then_skippable.end(), skippable.begin(), skippable.end());
  CHECK_FALSE(z.decompress(then_skippable, raw.size()));
  Bytes then_empty = c;
  const Bytes empty_frame = z.compress({});
  REQUIRE_FALSE(empty_frame.empty());
  then_empty.insert(then_empty.end(), empty_frame.begin(), empty_frame.end());
  CHECK_FALSE(z.decompress(then_empty, raw.size()));
  // The context still works after every refusal.
  CHECK(z.decompress(c, raw.size()) == raw);
}

TEST_CASE("zstd refuses a frame whose content size is missing or not the declared size") {
  ZstdCompressor z;
  const Bytes raw = patterned(50'000);
  const Bytes c = z.compress(raw);
  CHECK_FALSE(z.decompress(c, raw.size() - 1));
  CHECK_FALSE(z.decompress(c, raw.size() + 1));
  CHECK_FALSE(z.decompress(c, 0));
  // No content size in the header: refused even with the right declared size.
  CHECK_FALSE(z.decompress(frameWith(raw, false, true), raw.size()));
  const Bytes streamed = streamedFrame(raw);
  CHECK(ZSTD_getFrameContentSize(streamed.data(), streamed.size()) == ZSTD_CONTENTSIZE_UNKNOWN);
  CHECK_FALSE(z.decompress(streamed, raw.size()));
  // Without a checksum but otherwise right it is still accepted: the SHA-256 checks the bytes.
  CHECK(z.decompress(frameWith(raw, true, false), raw.size()) == raw);
}

TEST_CASE("zstd refuses a frame that would overflow its buffer, and a huge window allocates nothing") {
  ZstdCompressor z;
  // Blocks that hold more than the header claims: a 128 KiB frame (single segment, so a 4-byte
  // content size right after the descriptor) rewritten to claim 1000 bytes.
  const Bytes raw = noise(128 * 1024, 9);
  Bytes c = frameWith(raw, true, false);
  REQUIRE(ZSTD_getFrameContentSize(c.data(), c.size()) == raw.size());
  REQUIRE((std::to_integer<unsigned>(c[4]) & 0xE0) == 0xA0);  // 4-byte size field, single segment
  c[5] = std::byte{0xE8};
  c[6] = std::byte{0x03};
  c[7] = std::byte{0};
  c[8] = std::byte{0};
  REQUIRE(ZSTD_getFrameContentSize(c.data(), c.size()) == 1000);
  CHECK_FALSE(z.decompress(c, 1000));

  // A 1 GiB window with a 4 MiB content size, as a hostile frame might declare to make the decoder
  // allocate: a 4 MiB frame with a 1 MiB window (so a window byte is present), its window byte
  // rewritten to 2^30. One-pass decompression writes straight into the 4 MiB buffer and allocates
  // no window, so the frame decodes and memory stays at the declared raw size.
  ZSTD_CCtx* cc = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, 3);
  ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, 20);
  const Bytes big = patterned(4 << 20);
  Bytes wide(ZSTD_compressBound(big.size()));
  const std::size_t n = ZSTD_compress2(cc, wide.data(), wide.size(), big.data(), big.size());
  ZSTD_freeCCtx(cc);
  REQUIRE_FALSE(ZSTD_isError(n));
  wide.resize(n);
  REQUIRE((std::to_integer<unsigned>(wide[4]) & 0x20) == 0);  // not single segment: a window byte
  CHECK(z.decompress(wide, big.size()) == big);                 // as made, it is fine
  wide[5] = std::byte{(30 - 10) << 3};
  ZSTD_frameHeader fh{};
  REQUIRE(ZSTD_getFrameHeader(&fh, wide.data(), wide.size()) == 0);
  REQUIRE(fh.windowSize == (1ull << 30));
  CHECK(z.decompress(wide, big.size()) == big);
  CHECK_FALSE(z.decompress(wide, big.size() - 1));
}

TEST_CASE("a zstd transfer crosses in chunks and is refused over the compressed cap") {
  REQUIRE(crypto::initialize());
  ZstdCompressor z;
  StateIdentity id;
  id.build_id.fill(0xB1);
  id.module_sha256.fill(0xB2);
  id.platform = 1;
  id.state_format_version = 3;
  id.state_raw_cap = 8 << 20;
  const Bytes raw = patterned(5 << 20);
  OutgoingTransfer out = makeTransfer(9, TransferKind::state, TransferPurpose::recovery, 120, id, raw, z, 3, 3);
  CHECK(out.header.raw_size == raw.size());
  CHECK(out.header.compressed_size == out.data->size());
  CHECK(out.data->size() < raw.size());
  CHECK(checkTransfer(out.header, id, JoinKind::private_room, 0, 1000) == TransferCheck::ok);
  IncomingTransfer in(out.header);
  for (std::size_t at = 0; at < out.data->size(); at += kChunkSize) {
    const std::size_t n = std::min(kChunkSize, out.data->size() - at);
    REQUIRE(in.add(TransferChunk{9, at, std::span<const std::byte>(*out.data).subspan(at, n)}));
  }
  const auto got = in.finish(z);
  REQUIRE(got);
  CHECK(*got == raw);

  // Over 32 MiB compressed, or a raw size over the build's cap: refused before any body.
  TransferBegin over = out.header;
  over.compressed_size = kStateCompressedCap + 1;
  CHECK(checkTransfer(over, id, JoinKind::private_room, 0, 1000) == TransferCheck::too_large);
  over = out.header;
  over.raw_size = id.state_raw_cap + 1;
  CHECK(checkTransfer(over, id, JoinKind::private_room, 0, 1000) == TransferCheck::too_large);
  // A header that lies about the raw size: the frame's content size does not match.
  TransferBegin lie = out.header;
  lie.raw_size = raw.size() + 1;
  IncomingTransfer liar(lie);
  for (std::size_t at = 0; at < out.data->size(); at += kChunkSize) {
    const std::size_t n = std::min(kChunkSize, out.data->size() - at);
    REQUIRE(liar.add(TransferChunk{9, at, std::span<const std::byte>(*out.data).subspan(at, n)}));
  }
  CHECK_FALSE(liar.finish(z));
}
