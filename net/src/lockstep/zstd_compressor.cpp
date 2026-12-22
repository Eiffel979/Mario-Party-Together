#include "mpt/net/lockstep/zstd_compressor.h"

#include <cstdint>
#include <new>

#include <zstd.h>

namespace mpt::net::lockstep {

ZstdCompressor::ZstdCompressor() : cctx_(ZSTD_createCCtx()), dctx_(ZSTD_createDCtx()) {
  if (!cctx_ || !dctx_) {
    ZSTD_freeCCtx(cctx_);
    ZSTD_freeDCtx(dctx_);
    throw std::bad_alloc();
  }
  // Single-threaded, so the same input always gives the same frame on one zstd version.
  ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, kLevel);
  ZSTD_CCtx_setParameter(cctx_, ZSTD_c_contentSizeFlag, 1);
  ZSTD_CCtx_setParameter(cctx_, ZSTD_c_checksumFlag, 1);
}

ZstdCompressor::~ZstdCompressor() {
  ZSTD_freeCCtx(cctx_);
  ZSTD_freeDCtx(dctx_);
}

std::vector<std::byte> ZstdCompressor::compress(std::span<const std::byte> raw) {
  std::vector<std::byte> out(ZSTD_compressBound(raw.size()));
  const std::size_t n = ZSTD_compress2(cctx_, out.data(), out.size(), raw.data(), raw.size());
  if (ZSTD_isError(n)) {
    ZSTD_CCtx_reset(cctx_, ZSTD_reset_session_only);
    return {};
  }
  out.resize(n);
  return out;
}

std::optional<std::vector<std::byte>> ZstdCompressor::decompress(std::span<const std::byte> compressed,
                                                                 std::size_t raw_size) {
  const void* src = compressed.data();
  const std::size_t size = compressed.size();
  // Exactly one ordinary frame: its magic first, and it ends where the data ends.
  if (size < 4) return std::nullopt;
  std::uint32_t magic = 0;
  for (std::size_t i = 0; i < 4; ++i) magic |= std::to_integer<std::uint32_t>(compressed[i]) << (8 * i);
  if (magic != ZSTD_MAGICNUMBER) return std::nullopt;
  const std::size_t frame = ZSTD_findFrameCompressedSize(src, size);
  if (ZSTD_isError(frame) || frame != size) return std::nullopt;
  // The content size must be written and be the declared raw size.
  const unsigned long long declared = ZSTD_getFrameContentSize(src, size);
  if (declared == ZSTD_CONTENTSIZE_UNKNOWN || declared == ZSTD_CONTENTSIZE_ERROR) return std::nullopt;
  if (declared != static_cast<unsigned long long>(raw_size)) return std::nullopt;

  std::vector<std::byte> out(raw_size);
  const std::size_t n = ZSTD_decompressDCtx(dctx_, out.data(), out.size(), src, size);
  if (ZSTD_isError(n)) {
    ZSTD_DCtx_reset(dctx_, ZSTD_reset_session_only);
    return std::nullopt;
  }
  if (n != raw_size) return std::nullopt;
  return out;
}

}  // namespace mpt::net::lockstep
