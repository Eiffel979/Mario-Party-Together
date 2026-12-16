#include "mpt/net/wire/messages.h"

#include <algorithm>

#include "mpt/net/wire/byte_io.h"

namespace mpt::net::wire {

namespace {

constexpr std::size_t kMessageHeader = 5;  // type u16, flags u8, length u16
constexpr std::size_t kReliableExtra = 2;  // rel_seq u16
constexpr std::size_t kFragmentExtra = 6;  // frag_msg_id, frag_index, frag_count u16

std::size_t headerSize(std::uint8_t flags) {
  std::size_t n = kMessageHeader;
  if (flags & kFlagReliable) n += kReliableExtra;
  if (flags & kFlagFragment) n += kFragmentExtra;
  return n;
}

bool flagsValid(std::uint8_t flags) {
  if ((flags & ~kKnownFlags) != 0) return false;
  if ((flags & kFlagFragment) && !(flags & kFlagReliable)) return false;  // only reliable messages fragment
  return true;
}

}  // namespace

MessageStreamReader::MessageStreamReader(std::span<const std::byte> plaintext) : data_(plaintext) {
  if (plaintext.size() < kDataPrefixSize || plaintext.size() > kMaxBody) {
    failed_ = true;
    return;
  }
  ByteReader r(plaintext);
  DataPrefix p;
  p.ack = r.u64();
  p.ack_bits = r.u32();
  prefix_ = p;
  pos_ = kDataPrefixSize;
}

MessageStreamReader::Next MessageStreamReader::next(MessageView& out) {
  if (failed_) return Next::malformed;
  if (pos_ == data_.size()) return Next::end;
  ByteReader r(data_.subspan(pos_));
  MessageView m;
  m.type = r.u16();
  m.flags = r.u8();
  const std::uint16_t length = r.u16();
  if (!r.ok() || !flagsValid(m.flags)) {
    failed_ = true;
    return Next::malformed;
  }
  if (m.reliable()) m.rel_seq = r.u16();
  if (m.fragment()) {
    m.frag_msg_id = r.u16();
    m.frag_index = r.u16();
    m.frag_count = r.u16();
  }
  m.body = r.bytes(length);
  if (!r.ok()) {
    failed_ = true;
    return Next::malformed;
  }
  pos_ += r.position();
  out = m;
  return Next::message;
}

MessageStreamWriter::MessageStreamWriter(const DataPrefix& prefix) {
  out_.reserve(kMaxBody);
  ByteWriter w(out_, kMaxBody);
  w.u64(prefix.ack);
  w.u32(prefix.ack_bits);
}

std::size_t MessageStreamWriter::encodedSize(std::uint8_t flags, std::size_t body_size) {
  return headerSize(flags) + body_size;
}

std::size_t MessageStreamWriter::maxBody(std::uint8_t flags) const {
  const std::size_t room = kMaxBody - out_.size();
  const std::size_t header = headerSize(flags);
  return room > header ? std::min<std::size_t>(room - header, 0xFFFF) : 0;
}

bool MessageStreamWriter::add(const MessageView& m) {
  if (!flagsValid(m.flags) || m.body.size() > 0xFFFF) return false;
  if (out_.size() + encodedSize(m.flags, m.body.size()) > kMaxBody) return false;
  ByteWriter w(out_, kMaxBody);
  w.u16(m.type);
  w.u8(m.flags);
  w.u16(static_cast<std::uint16_t>(m.body.size()));
  if (m.reliable()) w.u16(m.rel_seq);
  if (m.fragment()) {
    w.u16(m.frag_msg_id);
    w.u16(m.frag_index);
    w.u16(m.frag_count);
  }
  w.bytes(m.body);
  return w.ok();
}

Reassembler::Result Reassembler::add(const MessageView& f, std::uint64_t now_us, Complete& out) {
  if (!f.fragment() || !f.reliable() || f.frag_count < 2 || f.frag_count > kMaxFragments ||
      f.frag_index >= f.frag_count) {
    return Result::malformed;
  }
  auto it = std::find_if(slots_.begin(), slots_.end(), [&](const Slot& s) { return s.msg_id == f.frag_msg_id; });
  if (it == slots_.end()) {
    if (slots_.size() >= kMaxConcurrent) return Result::malformed;  // a fifth reassembly (R15-8)
    Slot s;
    s.msg_id = f.frag_msg_id;
    s.type = f.type;
    s.flags = f.flags;
    s.count = f.frag_count;
    s.parts.resize(f.frag_count);
    slots_.push_back(std::move(s));
    it = std::prev(slots_.end());
  }
  Slot& s = *it;
  if (s.type != f.type || s.flags != f.flags || s.count != f.frag_count) return Result::malformed;
  auto& part = s.parts[f.frag_index];
  if (part) {
    // The reliable layer delivers each fragment once. An identical repeat is harmless; a
    // different one is a bug or an attack.
    if (!std::equal(part->begin(), part->end(), f.body.begin(), f.body.end())) return Result::malformed;
    s.last_us = now_us;
    return Result::pending;
  }
  if (f.body.empty() && f.frag_index + 1 != f.frag_count) return Result::malformed;
  if (s.total + f.body.size() > kMaxMessage) return Result::malformed;
  part.emplace(f.body.begin(), f.body.end());
  s.total += f.body.size();
  s.received++;
  s.last_us = now_us;
  if (s.received < s.count) return Result::pending;

  out.type = s.type;
  out.flags = static_cast<std::uint8_t>(s.flags & ~kFlagFragment);
  out.body.clear();
  out.body.reserve(s.total);
  for (auto& p : s.parts) out.body.insert(out.body.end(), p->begin(), p->end());
  slots_.erase(it);
  return Result::complete;
}

bool Reassembler::timedOut(std::uint64_t now_us) {
  for (const Slot& s : slots_) {
    if (now_us >= s.last_us && now_us - s.last_us >= kTimeoutUs) {
      slots_.clear();
      return true;
    }
  }
  return false;
}

bool ReplayWindow::test(std::uint64_t seq) const {
  const std::uint64_t i = seq % kSize;
  return (bits_[i / 64] >> (i % 64)) & 1u;
}

void ReplayWindow::set(std::uint64_t seq) {
  const std::uint64_t i = seq % kSize;
  bits_[i / 64] |= std::uint64_t{1} << (i % 64);
}

void ReplayWindow::clearBit(std::uint64_t seq) {
  const std::uint64_t i = seq % kSize;
  bits_[i / 64] &= ~(std::uint64_t{1} << (i % 64));
}

bool ReplayWindow::fresh(std::uint64_t seq) const {
  if (!any_ || seq > highest_) return true;
  if (highest_ - seq >= kSize) return false;  // older than the window
  return !test(seq);
}

void ReplayWindow::accept(std::uint64_t seq) {
  if (!fresh(seq)) return;
  if (!any_) {
    any_ = true;
    highest_ = seq;
    bits_.fill(0);
    set(seq);
    return;
  }
  if (seq > highest_) {
    const std::uint64_t advance = seq - highest_;
    if (advance >= kSize) {
      bits_.fill(0);
    } else {
      for (std::uint64_t s = highest_ + 1; s <= seq; ++s) clearBit(s);
    }
    highest_ = seq;
  }
  set(seq);
}

}  // namespace mpt::net::wire
