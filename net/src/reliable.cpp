#include "mpt/net/reliable.h"

#include <algorithm>
#include <utility>

#include "mpt/net/wire/byte_io.h"

namespace mpt::net {

namespace {

using wire::DataPrefix;
using wire::kFlagCritical;
using wire::kFlagFragment;
using wire::kFlagReliable;
using wire::MessageStreamReader;
using wire::MessageStreamWriter;
using wire::MessageView;

constexpr std::size_t kMaxPongsDue = 8;
constexpr std::size_t kPingsRemembered = 8;

std::size_t bodyRoom(std::uint8_t flags) {
  return wire::kMaxBody - wire::kDataPrefixSize - MessageStreamWriter::encodedSize(flags, 0);
}

bool inTransportRange(std::uint16_t type) { return type >= 0x0001 && type <= kTransportRangeEnd; }

std::vector<std::byte> u64Body(std::uint64_t v) {
  std::vector<std::byte> out;
  wire::ByteWriter w(out, 8);
  w.u64(v);
  return out;
}

// Packs messages into as many payloads as needed, keeping per-payload bookkeeping.
class Packer {
 public:
  explicit Packer(const DataPrefix& prefix) : prefix_(prefix) {}

  struct Packet {
    std::vector<std::byte> payload;
    std::vector<std::uint16_t> rel_seqs;
    std::vector<std::uint64_t> tags;
  };

  void add(const MessageView& m, std::optional<std::uint64_t> tag = std::nullopt) {
    if (!writer_ || !writer_->add(m)) {
      finish();
      writer_.emplace(prefix_);
      writer_->add(m);  // always fits: bodies were checked against bodyRoom() when queued
    }
    if (m.reliable()) current_.rel_seqs.push_back(m.rel_seq);
    if (tag) current_.tags.push_back(*tag);
  }
  // True if m fits in the payload being filled (false if none is open).
  bool fits(const MessageView& m) const { return writer_ && writer_->maxBody(m.flags) >= m.body.size(); }
  void addEmpty() {
    finish();
    writer_.emplace(prefix_);
    finish();
  }
  // Payloads opened so far, counting the one being filled.
  std::size_t count() const { return packets_.size() + (writer_ ? 1 : 0); }
  std::vector<Packet> take() {
    finish();
    return std::move(packets_);
  }

 private:
  void finish() {
    if (!writer_) return;
    current_.payload = writer_->payload();
    packets_.push_back(std::move(current_));
    current_ = {};
    writer_.reset();
  }
  DataPrefix prefix_;
  std::optional<MessageStreamWriter> writer_;
  Packet current_;
  std::vector<Packet> packets_;
};

}  // namespace

std::size_t ReliableLink::maxUnreliableBody() { return bodyRoom(0); }
std::size_t ReliableLink::maxReliableBody() { return bodyRoom(kFlagReliable); }
std::size_t ReliableLink::maxFragmentBody() { return bodyRoom(kFlagReliable | kFlagFragment); }

ReliableLink::ReliableLink(std::uint64_t now_us) : created_us_(now_us), last_recv_us_(now_us) {}

// ---- sending ----

void ReliableLink::queueReliable(OutReliable m) {
  m.rel_seq = next_rel_seq_++;
  queued_bytes_ += m.body.size();
  outgoing_.push_back(std::move(m));
}

bool ReliableLink::sendReliable(std::uint16_t type, std::span<const std::byte> body, bool critical,
                                std::optional<std::uint64_t> tag) {
  if (closed() || inTransportRange(type) || type == 0 || body.size() > kMaxMessage ||
      queued_bytes_ + body.size() > kMaxQueuedBytes) {
    return false;
  }
  const std::uint8_t flags = static_cast<std::uint8_t>(kFlagReliable | (critical ? kFlagCritical : 0));
  if (body.size() <= maxReliableBody()) {
    OutReliable m;
    m.type = type;
    m.flags = flags;
    m.body.assign(body.begin(), body.end());
    m.tag = tag;
    queueReliable(std::move(m));
    return true;
  }
  const std::size_t piece = maxFragmentBody();
  const std::size_t count = (body.size() + piece - 1) / piece;  // at most 58 for 64 KiB
  const std::uint16_t msg_id = next_frag_id_++;
  for (std::size_t i = 0; i < count; ++i) {
    OutReliable m;
    m.type = type;
    m.flags = static_cast<std::uint8_t>(flags | kFlagFragment);
    m.frag_msg_id = msg_id;
    m.frag_index = static_cast<std::uint16_t>(i);
    m.frag_count = static_cast<std::uint16_t>(count);
    const std::size_t start = i * piece;
    const std::size_t len = std::min(piece, body.size() - start);
    m.body.assign(body.begin() + static_cast<std::ptrdiff_t>(start),
                  body.begin() + static_cast<std::ptrdiff_t>(start + len));
    if (i + 1 == count) m.tag = tag;
    queueReliable(std::move(m));
  }
  return true;
}

bool ReliableLink::sendUnreliable(std::uint16_t type, std::span<const std::byte> body, bool critical,
                                  std::optional<std::uint64_t> tag) {
  if (closed() || inTransportRange(type) || type == 0 || body.size() > maxUnreliableBody()) return false;
  OutUnreliable m;
  m.type = type;
  m.flags = critical ? kFlagCritical : 0;
  m.body.assign(body.begin(), body.end());
  m.tag = tag;
  unreliable_.push_back(std::move(m));
  return true;
}

std::uint64_t ReliableLink::rtoUs() const {
  if (!srtt_) return kInitialRtoUs;
  return std::clamp(*srtt_ + 4 * rttvar_, kMinRtoUs, kMaxRtoUs);
}

bool ReliableLink::due(const OutReliable& m, std::uint64_t now_us) const {
  if (m.sends == 0) return true;
  // Exponential backoff for repeated losses, capped.
  const std::uint64_t wait = std::min(rtoUs() << std::min<std::uint32_t>(m.sends - 1, 4), kMaxRtoUs);
  return now_us - m.last_sent_us >= wait;
}

DataPrefix ReliableLink::ackPrefix() const {
  DataPrefix p;
  p.ack = recv_highest_;
  p.ack_bits = recv_bits_;
  return p;
}

std::vector<std::vector<std::byte>> ReliableLink::flush(std::uint64_t now_us, std::uint64_t first_seq) {
  std::vector<std::vector<std::byte>> out;
  if (close_reason_) {
    if (close_sent_ || closed_by_peer_) return out;
    // One Close message, then silence.
    MessageStreamWriter w(ackPrefix());
    const std::byte reason{static_cast<std::uint8_t>(*close_reason_)};
    MessageView m;
    m.type = static_cast<std::uint16_t>(TransportMsg::close);
    m.body = std::span(&reason, 1);
    w.add(m);
    out.push_back(w.payload());
    close_sent_ = true;
    highest_sent_seq_ = first_seq;
    return out;
  }

  Packer packer(ackPrefix());

  // Pongs and the periodic ping first: they are small and their timing matters.
  std::vector<std::vector<std::byte>> bodies;  // keeps spans alive until packed
  bodies.reserve(pongs_due_.size() + 1);
  for (std::uint64_t token : pongs_due_) {
    bodies.push_back(u64Body(token));
    MessageView m;
    m.type = static_cast<std::uint16_t>(TransportMsg::pong);
    m.body = bodies.back();
    packer.add(m);
  }
  pongs_due_.clear();
  if (!pinged_ || now_us - last_ping_us_ >= kPingIntervalUs) {
    // The token is the time since the link was made, not the raw clock, so it does not reveal
    // how long this machine has been up (qa A8, #153).
    const std::uint64_t token = now_us - created_us_;
    bodies.push_back(u64Body(token));
    MessageView m;
    m.type = static_cast<std::uint16_t>(TransportMsg::ping);
    m.body = bodies.back();
    packer.add(m);
    pinged_ = true;
    last_ping_us_ = now_us;
    pings_sent_.push_back(token);
    if (pings_sent_.size() > kPingsRemembered) pings_sent_.pop_front();
  }

  // Reliable messages that are new or due for a resend, within the send window.
  const std::size_t window = std::min(outgoing_.size(), kSendWindow);
  for (std::size_t i = 0; i < window; ++i) {
    OutReliable& r = outgoing_[i];
    if (r.acked || !due(r, now_us)) continue;
    MessageView m;
    m.type = r.type;
    m.flags = r.flags;
    m.rel_seq = r.rel_seq;
    m.frag_msg_id = r.frag_msg_id;
    m.frag_index = r.frag_index;
    m.frag_count = r.frag_count;
    m.body = r.body;
    // Pace: at most kMaxReliablePacketsPerFlush payloads; the rest wait for the next flush.
    if (!packer.fits(m) && packer.count() >= kMaxReliablePacketsPerFlush) break;
    packer.add(m);
    if (r.sends > 0) retransmissions_++;
    r.sends++;
    r.last_sent_us = now_us;
  }

  for (OutUnreliable& u : unreliable_) {
    MessageView m;
    m.type = u.type;
    m.flags = u.flags;
    m.body = u.body;
    packer.add(m, u.tag);
  }

  auto packets = packer.take();
  if (packets.empty() && (ack_due_ || !sent_any_ || now_us - last_send_us_ >= kKeepAliveUs)) {
    Packer empty(ackPrefix());
    empty.addEmpty();
    packets = empty.take();
  }
  unreliable_.clear();  // sent once, newest-wins: the app queues what it still wants

  for (std::size_t i = 0; i < packets.size(); ++i) {
    SentPacket sp;
    sp.seq = first_seq + i;
    sp.rel_seqs = std::move(packets[i].rel_seqs);
    sp.tags = std::move(packets[i].tags);
    sent_.push_back(std::move(sp));
    if (sent_.size() > kTrackedPackets) sent_.pop_front();
    out.push_back(std::move(packets[i].payload));
  }
  if (!out.empty()) {
    highest_sent_seq_ = first_seq + out.size() - 1;
    last_send_us_ = now_us;
    sent_any_ = true;
    ack_due_ = false;
  }
  return out;
}

// ---- receiving ----

void ReliableLink::ackPacket(SentPacket& p) {
  p.acked = true;
  for (std::uint16_t rel : p.rel_seqs) {
    if (outgoing_.empty()) break;
    const std::uint16_t index = static_cast<std::uint16_t>(rel - outgoing_.front().rel_seq);
    if (index < outgoing_.size()) outgoing_[index].acked = true;
  }
  acked_tags_.insert(acked_tags_.end(), p.tags.begin(), p.tags.end());
  while (!outgoing_.empty() && outgoing_.front().acked) {
    queued_bytes_ -= outgoing_.front().body.size();
    if (outgoing_.front().tag) delivered_tags_.push_back(*outgoing_.front().tag);
    outgoing_.pop_front();
  }
}

void ReliableLink::processAcks(const DataPrefix& prefix) {
  if (prefix.ack == 0) return;
  for (auto it = sent_.rbegin(); it != sent_.rend(); ++it) {
    SentPacket& p = *it;
    if (p.seq > prefix.ack) continue;
    const std::uint64_t behind = prefix.ack - p.seq;
    if (behind > 32) break;
    const bool hit = behind == 0 || ((prefix.ack_bits >> (behind - 1)) & 1u) != 0;
    if (hit && !p.acked) ackPacket(p);
  }
}

void ReliableLink::recordRtt(std::uint64_t sample) {
  if (!srtt_) {
    srtt_ = sample;
    rttvar_ = sample / 2;
  } else {
    const std::uint64_t diff = *srtt_ > sample ? *srtt_ - sample : sample - *srtt_;
    rttvar_ = (3 * rttvar_ + diff) / 4;
    srtt_ = (7 * *srtt_ + sample) / 8;
  }
  rtt_samples_.push_back(sample);
  if (rtt_samples_.size() > kRttSamplesKept) rtt_samples_.pop_front();
}

void ReliableLink::fail(CloseReason reason) {
  if (close_reason_) return;
  close_reason_ = reason;
  recv_buffer_.clear();
  reassembler_.clear();
  outgoing_.clear();
  queued_bytes_ = 0;
  unreliable_.clear();
  pongs_due_.clear();
}

void ReliableLink::close(CloseReason reason) { fail(reason); }

void ReliableLink::deliver(std::uint16_t type, std::uint8_t flags, std::vector<std::byte> body) {
  if (inTransportRange(type) || type == 0) {
    // Not a transport message this side knows (the known ones are unreliable and handled in
    // handleMessage). An unknown critical message ends the connection (§2.3).
    if ((flags & kFlagCritical) != 0) fail(CloseReason::protocol);
    return;
  }
  DeliveredMessage d;
  d.type = type;
  d.reliable = (flags & kFlagReliable) != 0;
  d.critical = (flags & kFlagCritical) != 0;
  d.body = std::move(body);
  delivered_.push_back(std::move(d));
}

void ReliableLink::handleMessage(const MessageView& m, std::uint64_t now_us) {
  if (!m.reliable()) {
    switch (m.type) {
      case static_cast<std::uint16_t>(TransportMsg::ping): {
        if (m.body.size() != 8) return fail(CloseReason::malformed);
        if (pongs_due_.size() < kMaxPongsDue) {
          wire::ByteReader r(m.body);
          pongs_due_.push_back(r.u64());
        }
        return;
      }
      case static_cast<std::uint16_t>(TransportMsg::pong): {
        if (m.body.size() != 8) return fail(CloseReason::malformed);
        wire::ByteReader r(m.body);
        const std::uint64_t token = r.u64();
        auto it = std::find(pings_sent_.begin(), pings_sent_.end(), token);
        const std::uint64_t age = now_us - created_us_;
        if (it == pings_sent_.end() || token > age) return;  // not one of ours, or answered
        pings_sent_.erase(it);
        recordRtt(age - token);
        return;
      }
      case static_cast<std::uint16_t>(TransportMsg::close): {
        if (m.body.size() != 1) return fail(CloseReason::malformed);
        const auto code = std::to_integer<std::uint8_t>(m.body[0]);
        fail(code <= static_cast<std::uint8_t>(CloseReason::protocol) ? static_cast<CloseReason>(code)
                                                                        : CloseReason::normal);
        closed_by_peer_ = true;
        return;
      }
      default:
        deliver(m.type, m.flags, std::vector<std::byte>(m.body.begin(), m.body.end()));
        return;
    }
  }

  // Reliable: keep it until everything before it has arrived.
  const std::uint16_t distance = static_cast<std::uint16_t>(m.rel_seq - recv_next_rel_);
  if (distance >= 0x8000) return;  // already delivered: our ack was lost, the packet acks it again
  if (distance >= kSendWindow) return fail(CloseReason::malformed);  // beyond any honest window
  if (recv_buffer_.count(m.rel_seq) != 0) return;                   // a resend we already hold
  InReliable in;
  in.type = m.type;
  in.flags = m.flags;
  in.frag_msg_id = m.frag_msg_id;
  in.frag_index = m.frag_index;
  in.frag_count = m.frag_count;
  in.body.assign(m.body.begin(), m.body.end());
  recv_buffer_.emplace(m.rel_seq, std::move(in));
}

void ReliableLink::deliverInOrder(std::uint64_t now_us) {
  for (;;) {
    if (closed()) return;
    auto it = recv_buffer_.find(recv_next_rel_);
    if (it == recv_buffer_.end()) return;
    InReliable in = std::move(it->second);
    recv_buffer_.erase(it);
    recv_next_rel_++;
    if ((in.flags & kFlagFragment) == 0) {
      deliver(in.type, in.flags, std::move(in.body));
      continue;
    }
    MessageView frag;
    frag.type = in.type;
    frag.flags = in.flags;
    frag.frag_msg_id = in.frag_msg_id;
    frag.frag_index = in.frag_index;
    frag.frag_count = in.frag_count;
    frag.body = in.body;
    wire::Reassembler::Complete done;
    switch (reassembler_.add(frag, now_us, done)) {
      case wire::Reassembler::Result::pending:
        break;
      case wire::Reassembler::Result::complete:
        deliver(done.type, done.flags, std::move(done.body));
        break;
      case wire::Reassembler::Result::malformed:
        return fail(CloseReason::malformed);
    }
  }
}

void ReliableLink::onPacket(std::uint64_t seq, std::span<const std::byte> plaintext, std::uint64_t now_us) {
  if (closed() || seq == 0) return;
  MessageStreamReader reader(plaintext);
  if (!reader.prefix()) return fail(CloseReason::malformed);
  if (reader.prefix()->ack > highest_sent_seq_) return fail(CloseReason::malformed);  // acks a packet never sent
  last_recv_us_ = now_us;

  // Remember the packet for our acks.
  if (seq > recv_highest_) {
    const std::uint64_t shift = seq - recv_highest_;
    if (recv_highest_ == 0 || shift > 32) {
      // Bit i stands for ack - 1 - i, so 32 bits reach back to ack - 32: an old highest further
      // back than that cannot be acknowledged here (its packet's resend will be).
      recv_bits_ = 0;
    } else {
      recv_bits_ = shift == 32 ? 0 : recv_bits_ << shift;
      recv_bits_ |= 1u << (shift - 1);
    }
    recv_highest_ = seq;
  } else if (seq < recv_highest_ && recv_highest_ - seq <= 32) {
    recv_bits_ |= 1u << (recv_highest_ - seq - 1);
  }

  processAcks(*reader.prefix());

  MessageView m;
  for (;;) {
    const auto next = reader.next(m);
    if (next == MessageStreamReader::Next::end) break;
    if (next == MessageStreamReader::Next::malformed) return fail(CloseReason::malformed);
    ack_due_ = true;  // any message makes the packet worth acknowledging
    handleMessage(m, now_us);
    if (closed()) return;
  }
  deliverInOrder(now_us);
}

void ReliableLink::update(std::uint64_t now_us) {
  if (closed()) return;
  if (reassembler_.timedOut(now_us)) return fail(CloseReason::timeout);
  if (now_us - last_recv_us_ >= kPeerLostUs) fail(CloseReason::timeout);
}

std::deque<DeliveredMessage> ReliableLink::takeDelivered() { return std::exchange(delivered_, {}); }

std::vector<std::uint64_t> ReliableLink::takeAckedTags() { return std::exchange(acked_tags_, {}); }
std::vector<std::uint64_t> ReliableLink::takeDeliveredTags() { return std::exchange(delivered_tags_, {}); }

}  // namespace mpt::net
