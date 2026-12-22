#include "mpt/net/lockstep/input_sender.h"

#include <algorithm>

namespace mpt::net::lockstep {

InputSender::InputSender(std::uint8_t seat_mask, std::uint64_t first_frame) : mask_(seat_mask), oldest_(first_frame) {}

void InputSender::set(std::uint64_t frame, const Pads& pads) {
  if (frame < oldest_) return;
  frames_.emplace(frame, pads);
}

std::uint64_t InputSender::contiguousEnd() const {
  std::uint64_t end = oldest_;
  for (auto it = frames_.find(oldest_); it != frames_.end() && it->first == end; ++it) ++end;
  return end;
}

std::vector<Pads> InputSender::range(std::uint64_t first, std::uint64_t end) const {
  std::vector<Pads> out;
  out.reserve(static_cast<std::size_t>(end - first));
  for (std::uint64_t f = first; f < end; ++f) out.push_back(frames_.at(f));
  return out;
}

std::vector<InputSender::Block> InputSender::build(std::size_t max_body) const {
  std::vector<Block> out;
  const std::uint64_t total_end = contiguousEnd();
  if (total_end == oldest_) return out;
  auto emit = [&](std::uint64_t first, std::uint64_t end) {
    const auto frames = range(first, end);
    Block b;
    encodeBlock(first, mask_, frames, b.body);
    b.tag = makeTag(first, frames.size());
    out.push_back(std::move(b));
  };
  auto fits = [&](std::uint64_t first, std::uint64_t end) {
    return end - first <= kMaxBlockFrames && blockSize(mask_, range(first, end)) <= max_body;
  };

  // First block: from the oldest unacknowledged frame, as far as it fits.
  std::uint64_t end = oldest_ + 1;
  while (end < total_end && fits(oldest_, end + 1)) ++end;
  emit(oldest_, end);
  if (end == total_end) return out;

  // Second block (R15-18): ends at the newest frame and starts as far back as fits.
  std::uint64_t start = total_end - 1;
  while (start > end && fits(start - 1, total_end)) --start;
  emit(start, total_end);
  return out;
}

void InputSender::onAcked(std::uint64_t tag) {
  const std::uint64_t first = tag >> 8;
  const std::uint64_t last = first + (tag & 0xFF);
  if (last < oldest_) return;  // old news
  if (frames_.empty() || first > frames_.rbegin()->first) return;  // not a block of ours
  acked_.insert({first, last});
  // Advance through acknowledged ranges that touch the oldest unacknowledged frame.
  std::uint64_t new_oldest = oldest_;
  for (auto it = acked_.begin(); it != acked_.end();) {
    if (it->first > new_oldest) break;
    new_oldest = std::max(new_oldest, it->second + 1);
    it = acked_.erase(it);
  }
  frames_.erase(frames_.begin(), frames_.lower_bound(new_oldest));
  oldest_ = new_oldest;
}

void InputSender::restartAt(std::uint64_t frame) {
  if (frame <= oldest_) return;
  oldest_ = frame;
  frames_.erase(frames_.begin(), frames_.lower_bound(frame));
  std::erase_if(acked_, [&](const auto& r) { return r.second < frame; });
}

}  // namespace mpt::net::lockstep
