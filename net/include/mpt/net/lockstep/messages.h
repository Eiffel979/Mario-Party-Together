#pragma once

// Lockstep messages (ADR 0015 §3.3-3.6), range 0x0200-0x02FF. All are critical: a peer that does
// not know one cannot take part in the session.
//
//   0x0201 Inputs          peer -> host, unreliable   an InputBlock for the peer's own seats
//   0x0202 ConfirmedInputs host -> peer, unreliable   an InputBlock for every seat (the truth)
//   0x0203 Checkpoint      peer -> host, reliable     {frame u64, hash u64}
//   0x0204 HostCheckpoint  host -> peer, reliable     {frame u64, hash u64}
//   0x0205 Desync          host -> peer, reliable     {frame u64, host_hash u64}
//   0x0206 SetInputDelay   host -> peer, reliable     {new_delay u8, effective_frame u64}
//   0x0207 Pause           host -> peer, reliable     {reason u8, seat_mask u8, frame u64}
//   0x0208 End             host -> peer, reliable     {reason u8, frame u64}
//   0x0209 Leave           peer -> host, reliable     empty: a clean leave (§3.6)
//
// Session states (§3.6): every transition is a reliable message from the host, applied at a frame
// boundary. `frame` in Pause and End is the first frame the host did not confirm: peers step the
// confirmed frames before it (they arrive with redundancy even after the pause) and none after.
// A Desync (§3.5) is itself the move to paused(desync). Resuming from a pause needs rejoin or
// resync (ADR 0014, P2-35); until then the host's only way out of a pause is End.
//
// InputBlock: first_frame u64, frame_count u8 (1..64), seat_mask u8 (bits 0..kMaxPlayers-1, not
// 0), then for each frame and each seat in the mask, in seat order: u8 0 (same pad as the previous
// frame in this block) or u8 1 followed by the 32-byte PadState, field by field, little-endian
// (core/input.h). Every seat of the first frame is sent in full, so a block never depends on
// another block (R15-7).

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mpt/core/input.h"

namespace mpt::net::lockstep {

enum class MsgType : std::uint16_t {
  inputs = 0x0201,
  confirmed_inputs = 0x0202,
  checkpoint = 0x0203,
  host_checkpoint = 0x0204,
  desync = 0x0205,
  set_input_delay = 0x0206,
  pause = 0x0207,
  end = 0x0208,
  leave = 0x0209,
};

inline constexpr std::size_t kMaxBlockFrames = 64;
inline constexpr std::size_t kPadWireSize = 32;
inline constexpr std::size_t kBlockHeaderSize = 10;  // first_frame, frame_count, seat_mask
inline constexpr std::uint8_t kAllSeats = (1u << kMaxPlayers) - 1;

using Pads = std::array<PadState, kMaxPlayers>;

struct InputBlock {
  std::uint64_t first_frame = 0;
  std::uint8_t seat_mask = 0;
  std::vector<Pads> frames;  // seats outside the mask are left at PadState{}
};

// Bytes an InputBlock of these frames takes (the frames hold the pads for every seat; only the
// seats in the mask are counted).
std::size_t blockSize(std::uint8_t seat_mask, std::span<const Pads> frames);
// Appends the encoded block. The caller keeps frames to 1..kMaxBlockFrames and the mask valid.
void encodeBlock(std::uint64_t first_frame, std::uint8_t seat_mask, std::span<const Pads> frames,
                 std::vector<std::byte>& out);
// nullopt if the bytes are not exactly one valid block: frame count 0 or over 64, a mask that is
// 0 or names a seat past kMaxPlayers, a first frame not sent in full, a marker other than 0 or 1,
// a frame range that wraps, or bytes left over.
std::optional<InputBlock> decodeBlock(std::span<const std::byte> body);

struct FrameHash {
  std::uint64_t frame = 0;
  std::uint64_t hash = 0;
};
std::vector<std::byte> encodeFrameHash(const FrameHash& v);
std::optional<FrameHash> decodeFrameHash(std::span<const std::byte> body);

struct SetInputDelay {
  std::uint8_t new_delay = 0;
  std::uint64_t effective_frame = 0;
};
std::vector<std::byte> encodeSetInputDelay(const SetInputDelay& v);
std::optional<SetInputDelay> decodeSetInputDelay(std::span<const std::byte> body);

// Values on the wire; anything else is malformed.
enum class PauseReason : std::uint8_t {
  peer_lost = 1,  // nothing for 10 s, a clean Leave or a protocol break (§3.6)
};
enum class EndWireReason : std::uint8_t {
  host_ended = 1,  // the host ended the session (from a pause, or at any time)
  desync = 2,      // the host ended it after a desync (§3.5, until ADR 0014)
  halted = 3,      // the host's title halted or faulted
};

struct Pause {
  PauseReason reason = PauseReason::peer_lost;
  std::uint8_t seat_mask = 0;  // every seat of the lost peer; not 0, bits below kMaxPlayers only
  std::uint64_t frame = 0;
};
std::vector<std::byte> encodePause(const Pause& v);
std::optional<Pause> decodePause(std::span<const std::byte> body);

struct End {
  EndWireReason reason = EndWireReason::host_ended;
  std::uint64_t frame = 0;
};
std::vector<std::byte> encodeEnd(const End& v);
std::optional<End> decodeEnd(std::span<const std::byte> body);

// The pad of a seat with no input yet (frames before the input delay, R15-14): a human seat is
// connected with nothing pressed; CPU and empty seats are all zero, as the offline shell gives.
PadState humanIdlePad();

}  // namespace mpt::net::lockstep
