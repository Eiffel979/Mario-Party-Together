#pragma once

// Bounded little-endian reader and writer for the netplay wire format (ADR 0015 §2, §2.4).
// The reader never reads past its span: a read that does not fit sets a sticky failure flag and
// returns zero, so a parser checks ok() once at the end instead of after every field.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mpt::net::wire {

class ByteReader {
 public:
  explicit ByteReader(std::span<const std::byte> data) : data_(data) {}

  std::uint8_t u8() { return static_cast<std::uint8_t>(read(1)); }
  std::uint16_t u16() { return static_cast<std::uint16_t>(read(2)); }
  std::uint32_t u32() { return static_cast<std::uint32_t>(read(4)); }
  std::uint64_t u64() { return read(8); }

  // The next n bytes, or an empty span (and failure) if fewer are left.
  std::span<const std::byte> bytes(std::size_t n) {
    if (!ok_ || n > remaining()) {
      ok_ = false;
      return {};
    }
    auto out = data_.subspan(pos_, n);
    pos_ += n;
    return out;
  }
  // Everything that is left.
  std::span<const std::byte> rest() { return bytes(remaining()); }

  std::size_t remaining() const { return data_.size() - pos_; }
  std::size_t position() const { return pos_; }
  bool ok() const { return ok_; }
  bool atEnd() const { return ok_ && pos_ == data_.size(); }

 private:
  std::uint64_t read(std::size_t n) {
    if (!ok_ || n > remaining()) {
      ok_ = false;
      return 0;
    }
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < n; ++i) {
      v |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(data_[pos_ + i])) << (8 * i);
    }
    pos_ += n;
    return v;
  }

  std::span<const std::byte> data_;
  std::size_t pos_ = 0;
  bool ok_ = true;
};

// Appends to a vector, never past a capacity limit. A write that would exceed the limit sets a
// sticky failure flag and writes nothing.
class ByteWriter {
 public:
  ByteWriter(std::vector<std::byte>& out, std::size_t limit) : out_(out), limit_(limit) {}

  void u8(std::uint8_t v) { write(v, 1); }
  void u16(std::uint16_t v) { write(v, 2); }
  void u32(std::uint32_t v) { write(v, 4); }
  void u64(std::uint64_t v) { write(v, 8); }
  void bytes(std::span<const std::byte> b) {
    if (!fits(b.size())) return;
    out_.insert(out_.end(), b.begin(), b.end());
  }
  void zeros(std::size_t n) {
    if (!fits(n)) return;
    out_.insert(out_.end(), n, std::byte{0});
  }

  bool fits(std::size_t n) {
    if (!ok_ || out_.size() + n > limit_) {
      ok_ = false;
      return false;
    }
    return true;
  }
  std::size_t room() const { return out_.size() >= limit_ ? 0 : limit_ - out_.size(); }
  bool ok() const { return ok_; }

 private:
  void write(std::uint64_t v, std::size_t n) {
    if (!fits(n)) return;
    for (std::size_t i = 0; i < n; ++i) out_.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFF));
  }

  std::vector<std::byte>& out_;
  std::size_t limit_;
  bool ok_ = true;
};

}  // namespace mpt::net::wire
