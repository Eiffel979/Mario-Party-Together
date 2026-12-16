#include "mpt/net/lockstep/messages.h"

#include "mpt/net/wire/byte_io.h"

namespace mpt::net::lockstep {

namespace {

using wire::ByteReader;
using wire::ByteWriter;

std::uint16_t u16Of(std::int16_t v) { return static_cast<std::uint16_t>(v); }
std::int16_t s16Of(std::uint16_t v) { return static_cast<std::int16_t>(v); }

void writePad(ByteWriter& w, const PadState& p) {
  w.u32(p.buttons);
  w.u16(u16Of(p.stick_x));
  w.u16(u16Of(p.stick_y));
  w.u16(u16Of(p.c_stick_x));
  w.u16(u16Of(p.c_stick_y));
  w.u8(p.trigger_l);
  w.u8(p.trigger_r);
  w.u8(p.connected);
  w.u8(p.reserved);
  for (std::int16_t a : p.accel) w.u16(u16Of(a));
  for (std::int16_t g : p.gyro) w.u16(u16Of(g));
  w.u16(u16Of(p.pointer_x));
  w.u16(u16Of(p.pointer_y));
}

PadState readPad(ByteReader& r) {
  PadState p;
  p.buttons = r.u32();
  p.stick_x = s16Of(r.u16());
  p.stick_y = s16Of(r.u16());
  p.c_stick_x = s16Of(r.u16());
  p.c_stick_y = s16Of(r.u16());
  p.trigger_l = r.u8();
  p.trigger_r = r.u8();
  p.connected = r.u8();
  p.reserved = r.u8();
  for (auto& a : p.accel) a = s16Of(r.u16());
  for (auto& g : p.gyro) g = s16Of(r.u16());
  p.pointer_x = s16Of(r.u16());
  p.pointer_y = s16Of(r.u16());
  return p;
}

bool maskValid(std::uint8_t mask) { return mask != 0 && (mask & ~kAllSeats) == 0; }

bool inMask(std::uint8_t mask, std::size_t seat) { return ((mask >> seat) & 1u) != 0; }

}  // namespace

PadState humanIdlePad() {
  PadState p;
  p.connected = 1;
  return p;
}

std::size_t blockSize(std::uint8_t seat_mask, std::span<const Pads> frames) {
  std::size_t size = kBlockHeaderSize;
  for (std::size_t f = 0; f < frames.size(); ++f) {
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      if (!inMask(seat_mask, s)) continue;
      const bool full = f == 0 || !(frames[f][s] == frames[f - 1][s]);
      size += full ? 1 + kPadWireSize : 1;
    }
  }
  return size;
}

void encodeBlock(std::uint64_t first_frame, std::uint8_t seat_mask, std::span<const Pads> frames,
                 std::vector<std::byte>& out) {
  ByteWriter w(out, out.size() + blockSize(seat_mask, frames));
  w.u64(first_frame);
  w.u8(static_cast<std::uint8_t>(frames.size()));
  w.u8(seat_mask);
  for (std::size_t f = 0; f < frames.size(); ++f) {
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      if (!inMask(seat_mask, s)) continue;
      if (f > 0 && frames[f][s] == frames[f - 1][s]) {
        w.u8(0);
      } else {
        w.u8(1);
        writePad(w, frames[f][s]);
      }
    }
  }
}

std::optional<InputBlock> decodeBlock(std::span<const std::byte> body) {
  ByteReader r(body);
  InputBlock b;
  b.first_frame = r.u64();
  const std::uint8_t count = r.u8();
  b.seat_mask = r.u8();
  if (!r.ok() || count == 0 || count > kMaxBlockFrames || !maskValid(b.seat_mask)) return std::nullopt;
  if (b.first_frame > UINT64_MAX - count) return std::nullopt;
  b.frames.resize(count);
  for (std::size_t f = 0; f < count; ++f) {
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      if (!inMask(b.seat_mask, s)) continue;
      const std::uint8_t marker = r.u8();
      if (marker == 1) {
        b.frames[f][s] = readPad(r);
        // A full pad equal to the seat's pad in the frame before must be sent as a repeat (0).
        // Refusing it keeps the encoding canonical: every block the decoder accepts re-encodes
        // to the same bytes, so two peers never disagree about what a body means.
        if (f > 0 && b.frames[f][s] == b.frames[f - 1][s]) return std::nullopt;
      } else if (marker == 0 && f > 0) {
        b.frames[f][s] = b.frames[f - 1][s];
      } else {
        return std::nullopt;  // an unknown marker, or a repeat in the first frame
      }
    }
  }
  if (!r.ok() || !r.atEnd()) return std::nullopt;
  return b;
}

std::vector<std::byte> encodeFrameHash(const FrameHash& v) {
  std::vector<std::byte> out;
  ByteWriter w(out, 16);
  w.u64(v.frame);
  w.u64(v.hash);
  return out;
}

std::optional<FrameHash> decodeFrameHash(std::span<const std::byte> body) {
  if (body.size() != 16) return std::nullopt;
  ByteReader r(body);
  FrameHash v;
  v.frame = r.u64();
  v.hash = r.u64();
  return v;
}

std::vector<std::byte> encodeSetInputDelay(const SetInputDelay& v) {
  std::vector<std::byte> out;
  ByteWriter w(out, 9);
  w.u8(v.new_delay);
  w.u64(v.effective_frame);
  return out;
}

std::optional<SetInputDelay> decodeSetInputDelay(std::span<const std::byte> body) {
  if (body.size() != 9) return std::nullopt;
  ByteReader r(body);
  SetInputDelay v;
  v.new_delay = r.u8();
  v.effective_frame = r.u64();
  return v;
}

std::vector<std::byte> encodePause(const Pause& v) {
  std::vector<std::byte> out;
  ByteWriter w(out, 10);
  w.u8(static_cast<std::uint8_t>(v.reason));
  w.u8(v.seat_mask);
  w.u64(v.frame);
  return out;
}

std::optional<Pause> decodePause(std::span<const std::byte> body) {
  if (body.size() != 10) return std::nullopt;
  ByteReader r(body);
  const std::uint8_t reason = r.u8();
  Pause v;
  v.seat_mask = r.u8();
  v.frame = r.u64();
  if (reason != static_cast<std::uint8_t>(PauseReason::peer_lost) || !maskValid(v.seat_mask)) return std::nullopt;
  v.reason = static_cast<PauseReason>(reason);
  return v;
}

std::vector<std::byte> encodeEnd(const End& v) {
  std::vector<std::byte> out;
  ByteWriter w(out, 9);
  w.u8(static_cast<std::uint8_t>(v.reason));
  w.u64(v.frame);
  return out;
}

std::optional<End> decodeEnd(std::span<const std::byte> body) {
  if (body.size() != 9) return std::nullopt;
  ByteReader r(body);
  const std::uint8_t reason = r.u8();
  End v;
  v.frame = r.u64();
  if (reason < static_cast<std::uint8_t>(EndWireReason::host_ended) ||
      reason > static_cast<std::uint8_t>(EndWireReason::halted)) {
    return std::nullopt;
  }
  v.reason = static_cast<EndWireReason>(reason);
  return v;
}

}  // namespace mpt::net::lockstep
