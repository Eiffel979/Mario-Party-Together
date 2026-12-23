#pragma once

// zstd behind ICompressor (ADR 0014 rule 10): level 3, one frame per transfer, with the content
// size always written. The receiver decompresses into exactly the declared raw size and refuses:
//   - anything that is not exactly one zstd frame (no skippable frames, nothing after it);
//   - a frame without a content size, or with one that differs from the declared raw size;
//   - output that would overflow that size, a corrupt block or a bad checksum.
// Decompression is one pass straight into that buffer, so a frame's declared window never makes
// the decoder allocate: memory is the declared raw size, which checkTransfer has capped. The caps
// on raw and compressed sizes stay with checkTransfer (32 MiB compressed until P2-11).

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "mpt/net/lockstep/transfer.h"

struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;

namespace mpt::net::lockstep {

class ZstdCompressor final : public ICompressor {
 public:
  static constexpr int kLevel = 3;

  ZstdCompressor();
  ~ZstdCompressor() override;
  ZstdCompressor(const ZstdCompressor&) = delete;
  ZstdCompressor& operator=(const ZstdCompressor&) = delete;

  // One frame with its content size and a checksum. Empty only if zstd itself fails.
  std::vector<std::byte> compress(std::span<const std::byte> raw) override;
  std::optional<std::vector<std::byte>> decompress(std::span<const std::byte> compressed,
                                                   std::size_t raw_size) override;

 private:
  ZSTD_CCtx_s* cctx_ = nullptr;
  ZSTD_DCtx_s* dctx_ = nullptr;
};

}  // namespace mpt::net::lockstep
