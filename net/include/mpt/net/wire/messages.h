#pragma once

// The decrypted inside of a data packet (ADR 0015 §2.2): an ack prefix, then a sequence of
// messages. Also the fragment reassembler (R15-8, R15-19) and the replay window (§1.2).

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mpt/net/wire/packet.h"

namespace mpt::net::wire {

enum MessageFlags : std::uint8_t {
  kFlagReliable = 0x01,
  kFlagCritical = 0x02,
  kFlagFragment = 0x04,
};
inline constexpr std::uint8_t kKnownFlags = kFlagReliable | kFlagCritical | kFlagFragment;

inline constexpr std::size_t kDataPrefixSize = 12;  // ack u64, ack_bits u32

struct DataPrefix {
  std::uint64_t ack = 0;       // latest packet sequence received from the other side
  std::uint32_t ack_bits = 0;  // bit i: packet ack - 1 - i was received
};

struct MessageView {
  std::uint16_t type = 0;
  std::uint8_t flags = 0;
  std::uint16_t rel_seq = 0;      // reliable messages only
  std::uint16_t frag_msg_id = 0;  // fragments only
  std::uint16_t frag_index = 0;
  std::uint16_t frag_count = 0;
  std::span<const std::byte> body;

  bool reliable() const { return (flags & kFlagReliable) != 0; }
  bool critical() const { return (flags & kFlagCritical) != 0; }
  bool fragment() const { return (flags & kFlagFragment) != 0; }
};

// Reads a decrypted data payload. Never trusts it: every length is checked against what is left.
class MessageStreamReader {
 public:
  enum class Next { message, end, malformed };

  explicit MessageStreamReader(std::span<const std::byte> plaintext);

  // nullopt if the payload is shorter than the prefix or longer than kMaxBody.
  const std::optional<DataPrefix>& prefix() const { return prefix_; }
  // The next message. After `malformed` the rest of the payload must be discarded.
  Next next(MessageView& out);

 private:
  std::span<const std::byte> data_;
  std::size_t pos_ = 0;
  std::optional<DataPrefix> prefix_;
  bool failed_ = false;
};

// Builds a data payload of at most kMaxBody bytes.
class MessageStreamWriter {
 public:
  explicit MessageStreamWriter(const DataPrefix& prefix);

  // Bytes a message with this flags and body size takes on the wire.
  static std::size_t encodedSize(std::uint8_t flags, std::size_t body_size);
  // The largest body that still fits for these flags (0 if not even the header fits).
  std::size_t maxBody(std::uint8_t flags) const;

  // Appends one message. Returns false (and appends nothing) if it does not fit, the flags are
  // unknown, a fragment is not reliable, or the body is longer than a u16 length.
  bool add(const MessageView& message);

  const std::vector<std::byte>& payload() const { return out_; }
  bool empty() const { return out_.size() == kDataPrefixSize; }

 private:
  std::vector<std::byte> out_;
};

// Puts fragmented reliable messages back together (ADR 0015 §2.2, R15-8, R15-19). The reliable
// layer delivers each fragment once, in any order.
class Reassembler {
 public:
  static constexpr std::size_t kMaxConcurrent = 4;
  static constexpr std::uint16_t kMaxFragments = 64;
  static constexpr std::size_t kMaxMessage = 64 * 1024;
  static constexpr std::uint64_t kTimeoutUs = 10'000'000;  // from the last fragment received

  enum class Result { pending, complete, malformed };

  struct Complete {
    std::uint16_t type = 0;
    std::uint8_t flags = 0;  // the fragment's flags without kFlagFragment
    std::vector<std::byte> body;
  };

  // Adds one fragment received at now_us. On `complete`, out holds the message and its buffers
  // are freed. On `malformed` the connection must be closed with `malformed`.
  Result add(const MessageView& fragment, std::uint64_t now_us, Complete& out);

  // True if a reassembly has had no fragment for kTimeoutUs: the connection must be closed with
  // `timeout`. Buffers are freed either way.
  bool timedOut(std::uint64_t now_us);

  std::size_t inProgress() const { return slots_.size(); }
  void clear() { slots_.clear(); }

 private:
  struct Slot {
    std::uint16_t msg_id = 0;
    std::uint16_t type = 0;
    std::uint8_t flags = 0;
    std::uint16_t count = 0;
    std::uint16_t received = 0;
    std::size_t total = 0;
    std::uint64_t last_us = 0;
    std::vector<std::optional<std::vector<std::byte>>> parts;
  };
  std::vector<Slot> slots_;
};

// Accepts each packet sequence number at most once, and nothing older than the window
// (ADR 0015 §1.2: 1024 packets).
class ReplayWindow {
 public:
  static constexpr std::uint64_t kSize = 1024;

  // True if seq would be accepted. Does not record it: call accept() once the packet has
  // authenticated, so a forged packet cannot burn a sequence number.
  bool fresh(std::uint64_t seq) const;
  void accept(std::uint64_t seq);
  std::optional<std::uint64_t> highest() const { return any_ ? std::optional(highest_) : std::nullopt; }

 private:
  bool test(std::uint64_t seq) const;
  void set(std::uint64_t seq);
  void clearBit(std::uint64_t seq);

  bool any_ = false;
  std::uint64_t highest_ = 0;
  std::array<std::uint64_t, kSize / 64> bits_{};
};

}  // namespace mpt::net::wire
