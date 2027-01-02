#pragma once

// Desync recovery and rejoin transfers (ADR 0014 rules 6-10; ADR 0015 amendment for P2-35),
// message range 0x0300-0x03FF. All are reliable and critical.
//
//   0x0301 TransferBegin  host -> peer  the header of one bulk object (below), 132 bytes
//   0x0302 TransferChunk  host -> peer  {transfer_id u32, offset u64, bytes 1..kChunkSize}
//   0x0303 Synced         peer -> host  {frame u64, hash u64}: loaded or re-simulated to `frame`
//   0x0304 Resume         host -> peer  {frame u64}: running again from `frame`
//   0x0305 RejoinAccepted host -> peer  {input_delay u8, new_delay u8, effective_frame u64}: the
//                                       host took this connection's rejoin; the delay schedule
//                                       from the pause frame on (ADR 0015 P2-34 item 17)
//
// A bulk object is a raw state (private peers only), or for a public rejoin the confirmed input
// log and the host's checkpoint trail. Each is compressed (zstd level 3 in the shell; an identity
// backend in tests) and sent as a TransferBegin followed by its chunks in order. The receiver
// checks the header before taking any chunk, and decompresses into a buffer of exactly the
// declared raw size (rule 10).
//
// TransferBegin: transfer_id u32 (not 0), kind u8, purpose u8, title u8, format_version u32,
// frame u64, build_id 32 bytes, module_sha256 32 bytes, platform u8, raw_size u64,
// compressed_size u64, sha256 32 bytes (of the raw bytes). `title` and `format_version` are 0
// unless kind is state. `module_sha256` (#189) is the sender's game module for a state, never all
// zero, and all zero for every other kind.

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/core/state.h"
#include "mpt/net/lockstep/core.h"

namespace mpt::net::lockstep {

enum class RecoveryMsg : std::uint16_t {
  transfer_begin = 0x0301,
  transfer_chunk = 0x0302,
  synced = 0x0303,
  resume = 0x0304,
  rejoin_accepted = 0x0305,
};

// ADR 0014 rule 6: how a peer joined this session.
enum class JoinKind : std::uint8_t {
  public_room = 0,  // from the room browser: never sent or loads a state
  private_room = 1,  // by invite code or direct address
};

// save_media and lobby_start belong together: the lobby's save media at the start (ADR 0015's
// P2-34 amendment, item 7). A session never takes them (checkTransfer: wrong_kind).
enum class TransferKind : std::uint8_t { state = 1, input_log = 2, trail = 3, save_media = 4 };
enum class TransferPurpose : std::uint8_t { recovery = 1, rejoin = 2, lobby_start = 3 };

using BuildId = std::array<std::uint8_t, 32>;
using Sha256 = std::array<std::uint8_t, 32>;

// What both sides must agree on before a state crosses (rule 10). The shell fills it from the
// runtime build and the session; tests make one up.
struct StateIdentity {
  BuildId build_id{};      // SHA-256 of the printed build ID's ASCII bytes (#189 item 5)
  Sha256 module_sha256{};  // the game module file this process loaded (#189); compared for states only
  std::uint8_t platform = 0;
  TitleId title = TitleId::mp4;
  std::uint32_t state_format_version = 0;
  std::uint64_t state_raw_cap = 32ull << 20;  // the build's documented raw size (P2-11 measures it)
};

inline constexpr std::size_t kTransferBeginSize = 132;
inline constexpr std::size_t kChunkSize = 16 * 1024;
inline constexpr std::uint64_t kStateCompressedCap = 32ull << 20;  // rule 10, until P2-11
inline constexpr std::uint64_t kInputLogRawCap = 128ull << 20;     // rule 9
inline constexpr std::uint64_t kInputLogCompressedCap = 32ull << 20;
inline constexpr std::uint64_t kTrailRawCap = 1ull << 20;
// zstd can grow incompressible input slightly; the trail's compressed cap allows for that.
inline constexpr std::uint64_t kTrailCompressedCap = kTrailRawCap + (64ull << 10);
inline constexpr std::size_t kTrailEntrySize = 24;  // frame u64, state hash u64, party digest u64 (ADR 0006)
// The latest frame any transfer may be for: as far as the trail cap reaches, floor(1 MiB / 24) =
// 43,690 checkpoints of 60 frames, 2,621,400 frames (about 12 hours at 60 fps). It bounds what a
// hostile host can make a peer allocate: an input log of that many frames, a trail, or a peer's
// own trail resized to a loaded state's frame.
inline constexpr std::uint64_t kMaxTransferFrame = (kTrailRawCap / kTrailEntrySize) * kCheckpointInterval;
static_assert(kMaxTransferFrame == 2'621'400);

struct TransferBegin {
  std::uint32_t transfer_id = 0;
  TransferKind kind = TransferKind::state;
  TransferPurpose purpose = TransferPurpose::recovery;
  std::uint8_t title = 0;
  std::uint32_t format_version = 0;
  std::uint64_t frame = 0;
  BuildId build_id{};
  Sha256 module_sha256{};  // all zero unless kind is state
  std::uint8_t platform = 0;
  std::uint64_t raw_size = 0;
  std::uint64_t compressed_size = 0;
  Sha256 sha256{};
};
std::vector<std::byte> encodeTransferBegin(const TransferBegin& v);
// nullopt unless exactly kTransferBeginSize bytes with a known kind and purpose, a transfer id
// that is not 0, title/format_version 0 for kinds other than state, and a module_sha256 that is
// set for a state and all zero for every other kind.
std::optional<TransferBegin> decodeTransferBegin(std::span<const std::byte> body);

struct TransferChunk {
  std::uint32_t transfer_id = 0;
  std::uint64_t offset = 0;
  std::span<const std::byte> bytes;  // into the decoded body
};
std::vector<std::byte> encodeTransferChunk(std::uint32_t transfer_id, std::uint64_t offset,
                                           std::span<const std::byte> bytes);
std::optional<TransferChunk> decodeTransferChunk(std::span<const std::byte> body);

// Synced reuses the FrameHash layout; Resume is a bare frame.
std::vector<std::byte> encodeResume(std::uint64_t frame);
std::optional<std::uint64_t> decodeResume(std::span<const std::byte> body);

// The host's answer to an accepted rejoin, before the first TransferBegin on that connection: the
// input delay in force at the pause frame and the change still pending after it, if any (the host
// holds one at most, qa A1). new_delay 0 means none, and then effective_frame is 0.
struct RejoinAccepted {
  std::uint8_t input_delay = 0;
  std::uint8_t new_delay = 0;
  std::uint64_t effective_frame = 0;
  friend bool operator==(const RejoinAccepted&, const RejoinAccepted&) = default;
};
std::vector<std::byte> encodeRejoinAccepted(const RejoinAccepted& a);
// Nullopt unless 10 bytes, both delays 2-15 (or new_delay 0 with effective_frame 0).
std::optional<RejoinAccepted> decodeRejoinAccepted(std::span<const std::byte> body);

// The compression behind every transfer. decompress() fills exactly raw_size bytes and fails
// (nullopt) if the data declares another size, would overflow it, or is corrupt (rule 10).
class ICompressor {
 public:
  virtual ~ICompressor() = default;
  virtual std::vector<std::byte> compress(std::span<const std::byte> raw) = 0;
  virtual std::optional<std::vector<std::byte>> decompress(std::span<const std::byte> compressed,
                                                           std::size_t raw_size) = 0;
};

// Stores bytes as they are. For tests; real transfers use ZstdCompressor (zstd_compressor.h).
class IdentityCompressor final : public ICompressor {
 public:
  std::vector<std::byte> compress(std::span<const std::byte> raw) override { return {raw.begin(), raw.end()}; }
  std::optional<std::vector<std::byte>> decompress(std::span<const std::byte> compressed,
                                                   std::size_t raw_size) override {
    if (compressed.size() != raw_size) return std::nullopt;
    return std::vector<std::byte>(compressed.begin(), compressed.end());
  }
};

// The confirmed inputs of frames [0, frames.size()), as consecutive {u16 length, InputBlock}
// records of up to 64 frames for every seat (rule 9 (a)).
std::vector<std::byte> encodeInputLog(std::span<const InputFrame> frames);
// The frames, or nullopt unless the records are valid, contiguous from frame 0 and end at
// exactly `frame_count`.
std::optional<std::vector<InputFrame>> decodeInputLog(std::span<const std::byte> raw, std::uint64_t frame_count);

// One checkpoint of the host's trail. The party digest is the Director's (ADR 0006 point 5): a
// receiver cannot rebuild it, so a re-simulating peer compares its own against it.
struct TrailEntry {
  std::uint64_t hash = 0;
  std::uint64_t party_digest = 0;
  bool operator==(const TrailEntry&) const = default;
};

// The host's trail at every checkpoint frame before `frame` (rule 9 (b)):
// {frame u64, hash u64, party_digest u64}. A frame missing from either input is sent as 0.
std::vector<std::byte> encodeTrail(const std::vector<std::uint64_t>& per_frame_hashes,
                                   const std::map<std::uint64_t, std::uint64_t>& party_digests, std::uint64_t frame);
// frame -> entry, or nullopt unless it holds exactly the checkpoint frames before `frame`, in order.
std::optional<std::map<std::uint64_t, TrailEntry>> decodeTrail(std::span<const std::byte> raw, std::uint64_t frame);
std::uint64_t checkpointsBefore(std::uint64_t frame);

// One object on its way out: the header, then its chunks as the link has room (rule 10's chunked
// channel, ADR 0015 §1.3).
struct OutgoingTransfer {
  TransferBegin header;
  // Compressed, and shared: one state sent to every peer is compressed once (withId).
  std::shared_ptr<const std::vector<std::byte>> data;
  std::size_t sent = 0;
  bool header_sent = false;
  bool done() const { return header_sent && sent == data->size(); }
};
// The same object under another transfer id, sharing its compressed bytes.
OutgoingTransfer withId(const OutgoingTransfer& t, std::uint32_t id);
// Builds the header and the compressed body.
OutgoingTransfer makeTransfer(std::uint32_t id, TransferKind kind, TransferPurpose purpose, std::uint64_t frame,
                              const StateIdentity& identity, std::span<const std::byte> raw,
                              ICompressor& compressor, std::uint8_t title = 0, std::uint32_t format_version = 0);

// Why a peer refuses a TransferBegin before taking its body (rule 10).
enum class TransferCheck : std::uint8_t { ok, wrong_build, wrong_kind, wrong_frame, too_large };
// The frame must lie in [min_frame, max_frame] and never past kMaxTransferFrame; a state only goes
// to a private peer.
TransferCheck checkTransfer(const TransferBegin& h, const StateIdentity& identity, JoinKind self,
                            std::uint64_t min_frame, std::uint64_t max_frame);

// One object on its way in.
class IncomingTransfer {
 public:
  explicit IncomingTransfer(const TransferBegin& header) : header_(header) {}
  // A chunk of this transfer. False if it is for another transfer, out of order or past the end.
  bool add(const TransferChunk& c);
  bool complete() const { return data_.size() == header_.compressed_size; }
  // Decompresses and checks the SHA-256. nullopt on any failure.
  std::optional<std::vector<std::byte>> finish(ICompressor& compressor) const;
  const TransferBegin& header() const { return header_; }

 private:
  TransferBegin header_;
  std::vector<std::byte> data_;
};

}  // namespace mpt::net::lockstep
