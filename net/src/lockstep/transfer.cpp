#include "mpt/net/lockstep/transfer.h"

#include <algorithm>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/messages.h"
#include "mpt/net/wire/byte_io.h"

namespace mpt::net::lockstep {

namespace {

using wire::ByteReader;
using wire::ByteWriter;

bool kindValid(std::uint8_t k) { return k >= 1 && k <= 4; }
bool purposeValid(std::uint8_t p) { return p >= 1 && p <= 3; }

}  // namespace

std::vector<std::byte> encodeTransferBegin(const TransferBegin& v) {
  std::vector<std::byte> out;
  ByteWriter w(out, kTransferBeginSize);
  w.u32(v.transfer_id);
  w.u8(static_cast<std::uint8_t>(v.kind));
  w.u8(static_cast<std::uint8_t>(v.purpose));
  w.u8(v.title);
  w.u32(v.format_version);
  w.u64(v.frame);
  w.bytes(std::as_bytes(std::span(v.build_id)));
  w.bytes(std::as_bytes(std::span(v.module_sha256)));
  w.u8(v.platform);
  w.u64(v.raw_size);
  w.u64(v.compressed_size);
  w.bytes(std::as_bytes(std::span(v.sha256)));
  return out;
}

std::optional<TransferBegin> decodeTransferBegin(std::span<const std::byte> body) {
  if (body.size() != kTransferBeginSize) return std::nullopt;
  ByteReader r(body);
  TransferBegin v;
  v.transfer_id = r.u32();
  const std::uint8_t kind = r.u8();
  const std::uint8_t purpose = r.u8();
  v.title = r.u8();
  v.format_version = r.u32();
  v.frame = r.u64();
  const auto build = r.bytes(32);
  const auto module = r.bytes(32);
  v.platform = r.u8();
  v.raw_size = r.u64();
  v.compressed_size = r.u64();
  const auto sha = r.bytes(32);
  if (!r.atEnd() || v.transfer_id == 0 || !kindValid(kind) || !purposeValid(purpose)) return std::nullopt;
  v.kind = static_cast<TransferKind>(kind);
  v.purpose = static_cast<TransferPurpose>(purpose);
  if (v.kind != TransferKind::state && (v.title != 0 || v.format_version != 0)) return std::nullopt;
  for (std::size_t i = 0; i < 32; ++i) {
    v.build_id[i] = std::to_integer<std::uint8_t>(build[i]);
    v.module_sha256[i] = std::to_integer<std::uint8_t>(module[i]);
    v.sha256[i] = std::to_integer<std::uint8_t>(sha[i]);
  }
  // A state names its module, and nothing else does (#189).
  if ((v.kind == TransferKind::state) == (v.module_sha256 == Sha256{})) return std::nullopt;
  return v;
}

std::vector<std::byte> encodeTransferChunk(std::uint32_t transfer_id, std::uint64_t offset,
                                           std::span<const std::byte> bytes) {
  std::vector<std::byte> out;
  ByteWriter w(out, 12 + bytes.size());
  w.u32(transfer_id);
  w.u64(offset);
  w.bytes(bytes);
  return out;
}

std::optional<TransferChunk> decodeTransferChunk(std::span<const std::byte> body) {
  if (body.size() <= 12 || body.size() > 12 + kChunkSize) return std::nullopt;
  ByteReader r(body);
  TransferChunk c;
  c.transfer_id = r.u32();
  c.offset = r.u64();
  c.bytes = r.rest();
  if (!r.ok() || c.transfer_id == 0) return std::nullopt;
  return c;
}

std::vector<std::byte> encodeRejoinAccepted(const RejoinAccepted& a) {
  std::vector<std::byte> out;
  ByteWriter w(out, 10);
  w.u8(a.input_delay);
  w.u8(a.new_delay);
  w.u64(a.effective_frame);
  return out;
}

std::optional<RejoinAccepted> decodeRejoinAccepted(std::span<const std::byte> body) {
  if (body.size() != 10) return std::nullopt;
  ByteReader r(body);
  RejoinAccepted a;
  a.input_delay = r.u8();
  a.new_delay = r.u8();
  a.effective_frame = r.u64();
  if (!validInputDelay(a.input_delay)) return std::nullopt;
  if (a.new_delay == 0 ? a.effective_frame != 0 : (!validInputDelay(a.new_delay) || a.effective_frame == 0)) {
    return std::nullopt;
  }
  return a;
}

std::vector<std::byte> encodeResume(std::uint64_t frame) {
  std::vector<std::byte> out;
  ByteWriter w(out, 8);
  w.u64(frame);
  return out;
}

std::optional<std::uint64_t> decodeResume(std::span<const std::byte> body) {
  if (body.size() != 8) return std::nullopt;
  ByteReader r(body);
  return r.u64();
}

// ---- input log and trail ----

std::vector<std::byte> encodeInputLog(std::span<const InputFrame> frames) {
  std::vector<std::byte> out;
  std::vector<Pads> chunk;
  for (std::size_t first = 0; first < frames.size(); first += kMaxBlockFrames) {
    const std::size_t n = std::min<std::size_t>(kMaxBlockFrames, frames.size() - first);
    chunk.clear();
    for (std::size_t i = 0; i < n; ++i) chunk.push_back(frames[first + i].pads);
    std::vector<std::byte> block;
    encodeBlock(frames[first].frame, kAllSeats, chunk, block);
    const auto len = static_cast<std::uint16_t>(block.size());
    out.push_back(static_cast<std::byte>(len & 0xFF));
    out.push_back(static_cast<std::byte>(len >> 8));
    out.insert(out.end(), block.begin(), block.end());
  }
  return out;
}

std::optional<std::vector<InputFrame>> decodeInputLog(std::span<const std::byte> raw, std::uint64_t frame_count) {
  std::vector<InputFrame> out;
  // Every frame costs at least one marker byte per seat, so a raw size below that cannot hold
  // frame_count frames: reserve only when it could, so a short hostile log reserves nothing.
  if (frame_count <= raw.size() / kMaxPlayers) out.reserve(static_cast<std::size_t>(frame_count));
  ByteReader r(raw);
  while (!r.atEnd()) {
    const std::uint16_t len = r.u16();
    const auto body = r.bytes(len);
    if (!r.ok()) return std::nullopt;
    const auto block = decodeBlock(body);
    if (!block || block->seat_mask != kAllSeats || block->first_frame != out.size()) return std::nullopt;
    for (const Pads& p : block->frames) {
      if (out.size() >= frame_count) return std::nullopt;
      InputFrame f;
      f.frame = out.size();
      f.pads = p;
      out.push_back(f);
    }
  }
  if (out.size() != frame_count) return std::nullopt;
  return out;
}

std::uint64_t checkpointsBefore(std::uint64_t frame) { return (frame + kCheckpointInterval - 1) / kCheckpointInterval; }

std::vector<std::byte> encodeTrail(const std::vector<std::uint64_t>& per_frame_hashes,
                                   const std::map<std::uint64_t, std::uint64_t>& party_digests, std::uint64_t frame) {
  std::vector<std::byte> out;
  ByteWriter w(out, checkpointsBefore(frame) * kTrailEntrySize);
  for (std::uint64_t c = 0; c < frame; c += kCheckpointInterval) {
    w.u64(c);
    w.u64(c < per_frame_hashes.size() ? per_frame_hashes[static_cast<std::size_t>(c)] : 0);
    const auto d = party_digests.find(c);
    w.u64(d == party_digests.end() ? 0 : d->second);
  }
  return out;
}

std::optional<std::map<std::uint64_t, TrailEntry>> decodeTrail(std::span<const std::byte> raw, std::uint64_t frame) {
  if (raw.size() != checkpointsBefore(frame) * kTrailEntrySize) return std::nullopt;
  std::map<std::uint64_t, TrailEntry> out;
  ByteReader r(raw);
  for (std::uint64_t c = 0; c < frame; c += kCheckpointInterval) {
    if (r.u64() != c) return std::nullopt;
    TrailEntry e;
    e.hash = r.u64();
    e.party_digest = r.u64();
    out[c] = e;
  }
  return out;
}

// ---- transfers ----

OutgoingTransfer makeTransfer(std::uint32_t id, TransferKind kind, TransferPurpose purpose, std::uint64_t frame,
                              const StateIdentity& identity, std::span<const std::byte> raw,
                              ICompressor& compressor, std::uint8_t title, std::uint32_t format_version) {
  OutgoingTransfer t;
  t.header.transfer_id = id;
  t.header.kind = kind;
  t.header.purpose = purpose;
  t.header.title = title;
  t.header.format_version = format_version;
  t.header.frame = frame;
  t.header.build_id = identity.build_id;
  if (kind == TransferKind::state) t.header.module_sha256 = identity.module_sha256;
  t.header.platform = identity.platform;
  t.header.raw_size = raw.size();
  t.header.sha256 = crypto::sha256(raw);
  t.data = std::make_shared<const std::vector<std::byte>>(compressor.compress(raw));
  t.header.compressed_size = t.data->size();
  return t;
}

OutgoingTransfer withId(const OutgoingTransfer& t, std::uint32_t id) {
  OutgoingTransfer out;
  out.header = t.header;
  out.header.transfer_id = id;
  out.data = t.data;
  return out;
}

TransferCheck checkTransfer(const TransferBegin& h, const StateIdentity& identity, JoinKind self,
                            std::uint64_t min_frame, std::uint64_t max_frame) {
  // The lobby's objects never cross in a session.
  if (h.kind == TransferKind::save_media || h.purpose == TransferPurpose::lobby_start) return TransferCheck::wrong_kind;
  if (h.build_id != identity.build_id || h.platform != identity.platform) return TransferCheck::wrong_build;
  // Before anything sized by the frame (the trail's checkpoint count would overflow near 2^64).
  if (h.frame > kMaxTransferFrame) return TransferCheck::wrong_frame;
  std::uint64_t raw_cap = 0;
  std::uint64_t compressed_cap = 0;
  switch (h.kind) {
    case TransferKind::state:
      // Rule 6: a public peer never loads a state.
      if (self != JoinKind::private_room) return TransferCheck::wrong_kind;
      if (h.title != static_cast<std::uint8_t>(identity.title) || h.format_version != identity.state_format_version) {
        return TransferCheck::wrong_build;
      }
      // A state holds code addresses of the module it was saved in (#189).
      if (h.module_sha256 != identity.module_sha256) return TransferCheck::wrong_build;
      raw_cap = identity.state_raw_cap;
      compressed_cap = kStateCompressedCap;
      break;
    case TransferKind::input_log:
      if (h.purpose != TransferPurpose::rejoin) return TransferCheck::wrong_kind;
      raw_cap = kInputLogRawCap;
      compressed_cap = kInputLogCompressedCap;
      break;
    case TransferKind::trail:
      if (h.purpose != TransferPurpose::rejoin) return TransferCheck::wrong_kind;
      if (h.raw_size != checkpointsBefore(h.frame) * kTrailEntrySize) return TransferCheck::too_large;
      raw_cap = kTrailRawCap;
      compressed_cap = kTrailCompressedCap;
      break;
    case TransferKind::save_media:
      return TransferCheck::wrong_kind;  // refused above; here for the switch
  }
  if (h.frame < min_frame || h.frame > max_frame) return TransferCheck::wrong_frame;
  if (h.raw_size > raw_cap || h.compressed_size > compressed_cap) return TransferCheck::too_large;
  return TransferCheck::ok;
}

bool IncomingTransfer::add(const TransferChunk& c) {
  if (c.transfer_id != header_.transfer_id || c.offset != data_.size()) return false;
  if (c.bytes.size() > header_.compressed_size - data_.size()) return false;
  data_.insert(data_.end(), c.bytes.begin(), c.bytes.end());
  return true;
}

std::optional<std::vector<std::byte>> IncomingTransfer::finish(ICompressor& compressor) const {
  if (!complete()) return std::nullopt;
  auto raw = compressor.decompress(data_, static_cast<std::size_t>(header_.raw_size));
  if (!raw || raw->size() != header_.raw_size) return std::nullopt;
  if (crypto::sha256(*raw) != header_.sha256) return std::nullopt;
  return raw;
}

}  // namespace mpt::net::lockstep
