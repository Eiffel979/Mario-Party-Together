#pragma once

// Sends a stream of per-frame pads with redundancy (ADR 0015 §3.3, R15-7, R15-18). Each block
// starts at the oldest frame the other side has not acknowledged and holds as many consecutive
// frames as fit one datagram. If that block stops short of the newest frame, a second block in its
// own datagram ends at the newest frame. Acknowledgement comes from the transport: each block is
// sent with a tag, and a packet ack reports the tag back (ReliableLink::takeAckedTags).

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "mpt/net/lockstep/messages.h"

namespace mpt::net::lockstep {

class InputSender {
 public:
  struct Block {
    std::vector<std::byte> body;
    std::uint64_t tag = 0;
  };

  // `first_frame` is the first frame this sender will ever hold.
  InputSender(std::uint8_t seat_mask, std::uint64_t first_frame);

  // Sets the pads for a frame. Frames may arrive out of order (a delay change, §3.4); a frame
  // already set or already acknowledged keeps its first pads.
  void set(std::uint64_t frame, const Pads& pads);
  // The blocks to send now, each at most max_body bytes, covering the frames held without a gap
  // from the oldest unacknowledged one: none if there are none.
  std::vector<Block> build(std::size_t max_body) const;
  // A tag from takeAckedTags(). Tags of other senders are harmless: they are checked.
  void onAcked(std::uint64_t tag);
  // Forgets every frame before `frame` and starts there (ADR 0014: the other side jumped to it).
  void restartAt(std::uint64_t frame);

  std::uint64_t oldestUnacked() const { return oldest_; }
  // One past the last frame held without a gap from oldestUnacked().
  std::uint64_t contiguousEnd() const;
  std::size_t held() const { return frames_.size(); }

  static std::uint64_t makeTag(std::uint64_t first, std::size_t count) { return (first << 8) | (count - 1); }

 private:
  std::vector<Pads> range(std::uint64_t first, std::uint64_t end) const;

  std::uint8_t mask_;
  std::uint64_t oldest_;
  std::map<std::uint64_t, Pads> frames_;                     // unacknowledged frames, oldest_ and up
  std::set<std::pair<std::uint64_t, std::uint64_t>> acked_;  // acked ranges past oldest_, [first, last]
};

}  // namespace mpt::net::lockstep
