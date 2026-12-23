#pragma once

// The delivery layer inside one connection (ADR 0015 §1.3, §2.2, §3.6): packet acks, reliable
// ordered messages with retransmission and fragmentation, unreliable messages, keep-alives,
// ping/pong RTT and closing. It works on decrypted payloads and packet sequence numbers only;
// SecureChannel encrypts underneath (see Connection). Nothing here reads a clock: every call
// takes the network layer's monotonic time in microseconds (§3.8).
//
// Transport messages (range 0x0001-0x00FF, §2.3), all unreliable:
//   0x0001 Ping  {token u64}   microseconds since the link was made; answered by a Pong
//   0x0002 Pong  {token u64}   the Ping's token, echoed
//   0x0003 Close {reason u8}   the sender has closed the connection
// An empty data payload (the ack prefix alone) is an ack or a keep-alive.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "mpt/net/wire/messages.h"

namespace mpt::net {

enum class TransportMsg : std::uint16_t { ping = 0x0001, pong = 0x0002, close = 0x0003 };
inline constexpr std::uint16_t kTransportRangeEnd = 0x00FF;

enum class CloseReason : std::uint8_t {
  normal = 0,     // Leave, or the app closed the connection
  malformed = 1,  // a protocol violation (§2.2, §2.4)
  timeout = 2,    // a reassembly or the peer timed out (§2.2, R15-19)
  protocol = 3,   // an unknown critical message: "protocol mismatch" (§2.3)
};

struct DeliveredMessage {
  std::uint16_t type = 0;
  bool reliable = false;
  bool critical = false;
  std::vector<std::byte> body;
};

class ReliableLink {
 public:
  // Limits.
  static constexpr std::size_t kSendWindow = 256;           // reliable messages in flight
  static constexpr std::size_t kMaxQueuedBytes = 1u << 20;  // reliable bodies waiting or in flight
  static constexpr std::size_t kMaxMessage = wire::Reassembler::kMaxMessage;
  static constexpr std::size_t kTrackedPackets = 1024;      // sent packets remembered for acks
  static constexpr std::size_t kMaxReliablePacketsPerFlush = 16;
  static constexpr std::size_t kRttSamplesKept = 50;
  // Timers.
  static constexpr std::uint64_t kKeepAliveUs = 250'000;    // §3.6: a packet at least every 250 ms
  static constexpr std::uint64_t kPingIntervalUs = 500'000;
  static constexpr std::uint64_t kInitialRtoUs = 500'000;
  static constexpr std::uint64_t kMinRtoUs = 100'000;
  static constexpr std::uint64_t kMaxRtoUs = 2'000'000;
  static constexpr std::uint64_t kPeerLostUs = 10'000'000;  // §3.6: nothing for 10 s

  // Largest bodies that go in one message without fragmenting.
  static std::size_t maxUnreliableBody();
  static std::size_t maxReliableBody();
  static std::size_t maxFragmentBody();

  explicit ReliableLink(std::uint64_t now_us);

  // Queues a reliable, ordered message. Bodies too large for one datagram are fragmented.
  // Returns false (and queues nothing) if the body is over kMaxMessage, the queue is full, the
  // type is in the transport range, or the link is closed. `tag`, if set, is reported by
  // takeDeliveredTags() once this message and every reliable message before it are acknowledged:
  // the peer then holds it in order (local only, nothing on the wire).
  bool sendReliable(std::uint16_t type, std::span<const std::byte> body, bool critical = false,
                    std::optional<std::uint64_t> tag = std::nullopt);
  // Queues an unreliable message for the next flush only. `tag`, if set, is reported by
  // takeAckedTags() once a packet carrying it is acknowledged. Returns false if the body does
  // not fit one datagram, the type is in the transport range, or the link is closed.
  bool sendUnreliable(std::uint16_t type, std::span<const std::byte> body, bool critical = false,
                      std::optional<std::uint64_t> tag = std::nullopt);

  // The payloads to send now; the i-th is sent as packet first_seq + i. Includes due
  // retransmissions, acks, pings, pongs and a keep-alive when needed. Empty if nothing is due.
  std::vector<std::vector<std::byte>> flush(std::uint64_t now_us, std::uint64_t first_seq);

  // A packet that authenticated (SecureChannel::open returned ok). Delivered messages go to
  // takeDelivered(). A protocol violation closes the link.
  void onPacket(std::uint64_t seq, std::span<const std::byte> plaintext, std::uint64_t now_us);

  // Timers that close the link: reassembly (10 s from the last fragment) and peer loss.
  void update(std::uint64_t now_us);

  // Closes the link; the next flush carries one Close message, then nothing more is sent.
  void close(CloseReason reason);

  std::deque<DeliveredMessage> takeDelivered();
  std::vector<std::uint64_t> takeAckedTags();
  std::vector<std::uint64_t> takeDeliveredTags();

  bool closed() const { return close_reason_.has_value(); }
  std::optional<CloseReason> closeReason() const { return close_reason_; }
  bool closedByPeer() const { return closed_by_peer_; }

  std::uint64_t lastReceiveUs() const { return last_recv_us_; }
  std::optional<std::uint64_t> smoothedRttUs() const { return srtt_; }
  const std::deque<std::uint64_t>& rttSamples() const { return rtt_samples_; }
  std::uint64_t rtoUs() const;
  std::size_t reliableInFlight() const { return outgoing_.size(); }
  std::size_t queuedBytes() const { return queued_bytes_; }
  std::uint64_t retransmissions() const { return retransmissions_; }

 private:
  struct OutReliable {
    std::uint16_t rel_seq = 0;
    std::uint16_t type = 0;
    std::uint8_t flags = 0;
    std::uint16_t frag_msg_id = 0;
    std::uint16_t frag_index = 0;
    std::uint16_t frag_count = 0;
    std::vector<std::byte> body;
    std::uint64_t last_sent_us = 0;
    std::uint32_t sends = 0;
    bool acked = false;
    std::optional<std::uint64_t> tag;  // on a message's last fragment
  };
  struct OutUnreliable {
    std::uint16_t type = 0;
    std::uint8_t flags = 0;
    std::vector<std::byte> body;
    std::optional<std::uint64_t> tag;
  };
  struct SentPacket {
    std::uint64_t seq = 0;
    std::vector<std::uint16_t> rel_seqs;
    std::vector<std::uint64_t> tags;
    bool acked = false;
  };
  struct InReliable {
    std::uint16_t type = 0;
    std::uint8_t flags = 0;
    std::uint16_t frag_msg_id = 0;
    std::uint16_t frag_index = 0;
    std::uint16_t frag_count = 0;
    std::vector<std::byte> body;
  };

  void queueReliable(OutReliable m);
  void processAcks(const wire::DataPrefix& prefix);
  void ackPacket(SentPacket& p);
  void handleMessage(const wire::MessageView& m, std::uint64_t now_us);
  void deliverInOrder(std::uint64_t now_us);
  void deliver(std::uint16_t type, std::uint8_t flags, std::vector<std::byte> body);
  void recordRtt(std::uint64_t sample_us);
  void fail(CloseReason reason);
  wire::DataPrefix ackPrefix() const;
  bool due(const OutReliable& m, std::uint64_t now_us) const;

  // Sending.
  std::uint16_t next_rel_seq_ = 0;
  std::uint16_t next_frag_id_ = 0;
  std::deque<OutReliable> outgoing_;  // in rel_seq order, oldest unacknowledged first
  std::size_t queued_bytes_ = 0;
  std::vector<OutUnreliable> unreliable_;
  std::deque<SentPacket> sent_;  // the last kTrackedPackets packets, in seq order
  std::vector<std::uint64_t> acked_tags_;
  std::vector<std::uint64_t> delivered_tags_;
  std::uint64_t last_send_us_ = 0;
  bool sent_any_ = false;
  std::uint64_t created_us_ = 0;  // Ping tokens count from here (qa A8)
  std::uint64_t last_ping_us_ = 0;
  bool pinged_ = false;
  std::vector<std::uint64_t> pongs_due_;
  std::deque<std::uint64_t> pings_sent_;  // tokens of the last pings, to check pongs against
  std::uint64_t highest_sent_seq_ = 0;
  std::uint64_t retransmissions_ = 0;

  // Receiving.
  std::uint64_t recv_highest_ = 0;  // 0: nothing received (sequence numbers start at 1)
  std::uint32_t recv_bits_ = 0;
  bool ack_due_ = false;
  std::uint16_t recv_next_rel_ = 0;
  std::map<std::uint16_t, InReliable> recv_buffer_;  // out-of-order reliable messages by rel_seq
  wire::Reassembler reassembler_;
  std::deque<DeliveredMessage> delivered_;
  std::uint64_t last_recv_us_ = 0;

  // RTT.
  std::optional<std::uint64_t> srtt_;
  std::uint64_t rttvar_ = 0;
  std::deque<std::uint64_t> rtt_samples_;

  std::optional<CloseReason> close_reason_;
  bool closed_by_peer_ = false;
  bool close_sent_ = false;
};

}  // namespace mpt::net
