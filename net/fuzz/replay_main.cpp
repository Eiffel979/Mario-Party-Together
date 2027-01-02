// Runs the wire fuzz target without libFuzzer: over every file or directory given on the
// command line (a corpus or crash files), then over a fixed, seeded set of valid inputs and
// mutations of them, so every compiler and CI job exercises it as a plain test.
//
//   mpt_net_fuzz_replay [--iterations N] [path...]

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <crtdbg.h>
#endif

#include "mpt/core/content_id.h"
#include "mpt/core/ruleset.h"
#include "mpt/net/candidates.h"
#include "mpt/net/direct_invite.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/net/lockstep/messages.h"
#include "mpt/net/lockstep/transfer.h"
#include "mpt/net/lockstep/zstd_compressor.h"
#include "mpt/net/sim/sim_rng.h"
#include "mpt/net/wire/messages.h"
#include "mpt/net/wire/packet.h"
#include "mpt/net/wire/stun.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);
extern std::uint64_t g_mpt_fuzz_case;  // fuzz_wire.cpp

namespace {

using namespace mpt::net::wire;
using Bytes = std::vector<std::uint8_t>;

void run(const Bytes& b) { LLVMFuzzerTestOneInput(b.data(), b.size()); }

Bytes toU8(const std::vector<std::byte>& v) {
  Bytes out(v.size());
  for (std::size_t i = 0; i < v.size(); ++i) out[i] = std::to_integer<std::uint8_t>(v[i]);
  return out;
}

// Valid inputs to mutate: every datagram type at its size, and message streams with plain,
// reliable and fragmented messages.
std::vector<Bytes> seeds() {
  std::vector<Bytes> out;
  const struct {
    PacketType type;
    std::size_t body;
  } kinds[] = {{PacketType::hs_init, kHsInitBody}, {PacketType::hs_cookie, kHsCookieBody},
               {PacketType::hs_resp, kHsRespBody}, {PacketType::data, kMinDataBody},
               {PacketType::data, kMaxSealedBody}, {PacketType::punch, kPunchBody},
               {PacketType::version_refused, kVersionRefusedBody}};
  for (const auto& k : kinds) {
    std::vector<std::byte> d;
    OuterHeader h;
    h.type = k.type;
    h.conn_id = 0x01020304;
    h.seq = 42;
    writeOuterHeader(h, d);
    d.resize(d.size() + k.body, std::byte{0x5A});
    out.push_back(toU8(d));
  }

  DataPrefix prefix;
  prefix.ack = 2;  // a packet the fuzzed ReliableLink has sent
  prefix.ack_bits = 0xFFFF0000u;
  MessageStreamWriter w(prefix);
  const std::byte body[40] = {};
  MessageView m;
  m.type = 3;
  m.body = std::span(body, 10);
  w.add(m);
  m.flags = kFlagReliable | kFlagCritical;
  m.rel_seq = 9;
  w.add(m);
  out.push_back(toU8(w.payload()));

  MessageStreamWriter frags(prefix);
  for (std::uint16_t i = 0; i < 3; ++i) {
    MessageView f;
    f.type = 0x20;
    f.flags = kFlagReliable | kFlagFragment;
    f.rel_seq = static_cast<std::uint16_t>(100 + i);
    f.frag_msg_id = 5;
    f.frag_index = i;
    f.frag_count = 3;
    f.body = std::span(body, i == 2 ? 7 : 40);
    frags.add(f);
  }
  out.push_back(toU8(frags.payload()));

  // A lockstep InputBlock with repeats and changes.
  std::vector<mpt::net::lockstep::Pads> frames(5);
  for (std::size_t f = 0; f < frames.size(); ++f) {
    for (std::size_t s = 0; s < mpt::kMaxPlayers; ++s) {
      frames[f][s].connected = 1;
      frames[f][s].buttons = static_cast<std::uint32_t>((f / 2) * 3 + s);
    }
  }
  std::vector<std::byte> block;
  mpt::net::lockstep::encodeBlock(40, mpt::net::lockstep::kAllSeats, frames, block);
  out.push_back(toU8(block));

  // Each lobby message (P2-34) at a valid encoding.
  namespace lb = mpt::net::lobby;
  lb::Hello hello;
  hello.app_version = "1.0.0";
  hello.core_contract_version = 1;
  hello.platform = "windows-x64";
  hello.dump_sha256[0] = 0xAB;
  hello.module_sha256[0] = 0xCD;
  hello.peer_tag[3] = 7;
  out.push_back(toU8(lb::encodeHello(hello)));
  hello.unpinned = true;
  hello.room_password = std::string("pa\xC3\xA9ss");
  out.push_back(toU8(lb::encodeHello(hello)));
  hello.rejoin = lb::HelloRejoin{2, {}};  // a returning player (#168)
  hello.rejoin->key[0] = 0x5A;
  out.push_back(toU8(lb::encodeHello(hello)));
  hello.room_password.reset();
  out.push_back(toU8(lb::encodeHello(hello)));
  lb::RejoinKey rk{};
  rk[31] = 0xC3;
  out.push_back(toU8(lb::encodeRejoinKey(rk)));
  out.push_back(toU8(lb::encodeRefuse(lb::Refuse{lb::RefuseReason::dump, std::string(64, 'a')})));
  out.push_back(toU8(lb::encodeRefuse(lb::Refuse{lb::RefuseReason::module, std::string(64, 'b')})));
  out.push_back(toU8(lb::encodeWelcome(300)));
  lb::LobbyState state;
  state.input_delay = 3;
  state.seats = {{lb::SeatWire::human, 0, 0}, {lb::SeatWire::human, 1, 0}, {lb::SeatWire::cpu, 0, 0}, {}};
  state.peers = {{1, true, 40}, {2, false, 0xFFFF}};
  out.push_back(toU8(lb::encodeLobbyState(state)));
  lb::StartSession start;
  start.start_id = 1;
  start.seed = 0x1234;
  start.seats = state.seats;
  start.input_delay = 3;
  start.checkpoint_interval = lb::kCheckpointInterval;
  out.push_back(toU8(lb::encodeStartSession(start)));
  start.save_media_mode = 1;
  start.save_media_size = 8192;
  start.save_media_sha256[5] = 9;
  out.push_back(toU8(lb::encodeStartSession(start)));
  out.push_back(toU8(lb::encodeSetReady(lb::SetReady{true, {}})));
  out.push_back(toU8(lb::encodeClaimSeats(2)));
  out.push_back(toU8(lb::encodeKicked(lb::KickReason::banned)));
  out.push_back(toU8(lb::encodeHostRefused(lb::HostRefused{lb::RefuseReason::host_values, lb::StartField::seats})));
  out.push_back(toU8(lb::encodeReady(lb::Ready{3, {}, {}})));
  out.push_back(toU8(lb::encodeGo(lb::Go{3, 0})));
  out.push_back(toU8(lb::encodeStartCancelled(3)));
  out.push_back(toU8(lb::encodeStartFailed(lb::StartFailed{3, lb::StartFailReason::boot_failed})));
  // Recovery transfers: a TransferBegin, a chunk, and zstd frames to mutate (ADR 0014 rule 10).
  namespace ls = mpt::net::lockstep;
  mpt::net::lockstep::ZstdCompressor zstd;
  std::vector<std::byte> transfer_body(3000);
  for (std::size_t i = 0; i < transfer_body.size(); ++i) transfer_body[i] = static_cast<std::byte>((i / 64) * 5);
  const auto frame = zstd.compress(transfer_body);
  out.push_back(toU8(frame));
  out.push_back(toU8(zstd.compress(std::vector<std::byte>(4096, std::byte{7}))));
  out.push_back(toU8(zstd.compress({})));
  ls::TransferBegin begin;
  begin.transfer_id = 5;
  begin.module_sha256[0] = 0xCD;
  begin.raw_size = transfer_body.size();
  begin.compressed_size = frame.size();
  out.push_back(toU8(ls::encodeTransferBegin(begin)));
  out.push_back(toU8(ls::encodeTransferChunk(5, 0, frame)));
  out.push_back(toU8(ls::encodeRejoinAccepted(ls::RejoinAccepted{4, 9, 1234})));  // item 17
  out.push_back(toU8(ls::encodeRejoinAccepted(ls::RejoinAccepted{15, 0, 0})));
  // The lobby's save media (P2-34 item 7): kind save_media for lobby_start, frame 0, no build or module.
  ls::TransferBegin media = begin;
  media.module_sha256 = {};
  media.kind = ls::TransferKind::save_media;
  media.purpose = ls::TransferPurpose::lobby_start;
  media.sha256[0] = 0x5A;
  out.push_back(toU8(ls::encodeTransferBegin(media)));
  // A STUN Binding success: XOR-MAPPED-ADDRESS, an optional attribute, MESSAGE-INTEGRITY and
  // FINGERPRINT (P2-37).
  {
    Bytes stun = {0x01, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
                  0x00, 0x20, 0x00, 0x08, 0x00, 0x01, 0xA1, 0x47, 0xE1, 0x12, 0xA6, 0x43,
                  0x80, 0x22, 0x00, 0x03, 'm', 'p', 't', 0x00,
                  0x00, 0x08, 0x00, 0x14};
    stun.resize(stun.size() + 20, 0x5A);
    const std::size_t len = stun.size() + 8 - 20;
    stun[2] = static_cast<std::uint8_t>(len >> 8);
    stun[3] = static_cast<std::uint8_t>(len & 0xFF);
    std::vector<std::byte> head(stun.size());
    for (std::size_t i = 0; i < stun.size(); ++i) head[i] = std::byte{stun[i]};
    const std::uint32_t fp = mpt::net::wire::stun::crc32(head) ^ 0x5354554Eu;
    for (int b : {0x80, 0x28, 0x00, 0x04}) stun.push_back(static_cast<std::uint8_t>(b));
    for (int shift = 24; shift >= 0; shift -= 8) stun.push_back(static_cast<std::uint8_t>(fp >> shift));
    out.push_back(stun);
  }
  out.push_back({});

  // Direct invites, as text and as the bytes behind it (fuzzInvite adds the checksum to those).
  for (const bool v6 : {false, true}) {
    mpt::net::DirectInvite invite;
    for (const char* ip : {v6 ? "2001:db8::5" : "203.0.113.5", "192.168.1.20"}) {
      invite.addresses.push_back(*mpt::net::parseIpLiteral(ip));
      invite.addresses.back().port = static_cast<std::uint16_t>(40000 + invite.addresses.size());
    }
    invite.host_key.fill(0x42);
    const std::string text = mpt::net::encodeDirectInvite(invite);
    out.emplace_back(text.begin(), text.end());
    Bytes raw = {1, static_cast<std::uint8_t>(v6 ? 3 : 2)};
    for (const auto& a : invite.addresses) {
      raw.insert(raw.end(), a.ip.begin(), a.ip.begin() + (a.family == mpt::net::NetAddress::Family::ipv6 ? 16 : 4));
      raw.push_back(static_cast<std::uint8_t>(a.port & 0xFF));
      raw.push_back(static_cast<std::uint8_t>(a.port >> 8));
    }
    raw.insert(raw.end(), 32, 0x42);
    out.push_back(raw);
  }

  // Canonical rulesets for the ruleset decoder: one with every field, and the smallest.
  {
    mpt::TitledRuleset full;
    full.title = mpt::TitleId::mp4;
    full.rules.seed = 0x00000000000000ffull;
    full.rules.board = *mpt::ContentId::parse("mp4.board.north");
    full.rules.turn_count = 25;
    full.rules.star_cost = 30;
    full.rules.bonus_stars = false;
    full.rules.minigame_time_limit_frames = 3600;
    full.rules.minigame_pool = {*mpt::ContentId::parse("mp4.minigame.alpha"),
                                *mpt::ContentId::parse("mp4.minigame.beta")};
    full.rules.starting_coins_per_seat = mpt::PerSeat{10, 20, 30, 40};
    full.rules.starting_stars_per_seat = mpt::PerSeat{0, 1, 0, 2};
    full.rules.title_options = {{"mp4.option.alpha", std::int64_t{-5}}, {"mp4.option.beta", std::string("slow")},
                                {"mp4.option.gamma", true}};
    mpt::TitledRuleset small;
    small.title = mpt::TitleId::mp1;
    for (const auto& r : {full, small}) {
      const auto enc = mpt::encode_canonical_ruleset(r);
      const auto* text = std::get_if<std::string>(&enc);
      if (text == nullptr) {
        std::fprintf(stderr, "seed ruleset does not encode\n");
        std::exit(2);
      }
      out.emplace_back(text->begin(), text->end());
    }
  }

  // Raw bodies whose first byte picks the handshake fuzz modes (fuzz_wire.cpp): bit 1 a valid
  // cookie, so Noise message 1 is read; bit 2 the right ephemeral echo; bits 4-5 the joiner's
  // endpoint too.
  // Bits 6-7: the world with an established connection and a half-open session (#159 A5/A6).
  for (std::uint8_t mode : {std::uint8_t{0x02}, std::uint8_t{0x06}, std::uint8_t{0x36}, std::uint8_t{0xC0},
                            std::uint8_t{0xC6}}) {
    Bytes raw(160, 0x5A);
    raw[0] = mode;
    out.push_back(raw);
  }
  return out;
}

Bytes mutate(const Bytes& seed, mpt::net::sim::SimRng& rng) {
  Bytes b = seed;
  const int edits = 1 + static_cast<int>(rng.below(8));
  for (int e = 0; e < edits; ++e) {
    switch (rng.below(6)) {
      case 0:  // flip a bit
        if (!b.empty()) b[rng.below(b.size())] ^= static_cast<std::uint8_t>(1u << rng.below(8));
        break;
      case 1:  // set a byte to an interesting value
        if (!b.empty()) {
          static const std::uint8_t vals[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x07, 0x40, 0x7F, 0x80, 0xFF};
          b[rng.below(b.size())] = vals[rng.below(std::size(vals))];
        }
        break;
      case 2:  // truncate
        if (!b.empty()) b.resize(rng.below(b.size()));
        break;
      case 3:  // append random bytes
        for (std::uint64_t n = rng.below(32); n > 0; --n) b.push_back(static_cast<std::uint8_t>(rng.next()));
        break;
      case 4:  // erase a range
        if (b.size() > 1) {
          const std::size_t at = rng.below(b.size());
          const std::size_t len = 1 + rng.below(std::min<std::size_t>(16, b.size() - at));
          b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + len));
        }
        break;
      default:  // duplicate a range (repeated messages and fragments)
        if (!b.empty()) {
          const std::size_t at = rng.below(b.size());
          const std::size_t len = 1 + rng.below(std::min<std::size_t>(64, b.size() - at));
          const Bytes chunk(b.begin() + static_cast<std::ptrdiff_t>(at),
                            b.begin() + static_cast<std::ptrdiff_t>(at + len));
          b.insert(b.begin() + static_cast<std::ptrdiff_t>(rng.below(b.size() + 1)), chunk.begin(), chunk.end());
        }
        break;
    }
  }
  return b;
}

// A .hex file (the checked-in regressions: text, so the compliance scan and reviewers can read
// them) holds hex byte pairs separated by whitespace; lines starting with '#' are comments.
Bytes fromHex(const Bytes& text) {
  Bytes out;
  int high = -1;
  bool comment = false;
  for (std::uint8_t c : text) {
    if (c == '\n') comment = false;
    if (comment) continue;
    if (c == '#') {
      comment = true;
      continue;
    }
    int v = -1;
    if (c >= '0' && c <= '9') v = c - '0';
    if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
    if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
    if (v < 0) continue;
    if (high < 0) {
      high = v;
    } else {
      out.push_back(static_cast<std::uint8_t>(high * 16 + v));
      high = -1;
    }
  }
  return out;
}

std::size_t replayPath(const std::filesystem::path& p) {
  std::size_t n = 0;
  auto one = [&](const std::filesystem::path& f) {
    std::ifstream in(f, std::ios::binary);
    const Bytes raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    run(f.extension() == ".hex" ? fromHex(raw) : raw);
    ++n;
  };
  if (std::filesystem::is_directory(p)) {
    for (const auto& e : std::filesystem::recursive_directory_iterator(p)) {
      if (e.is_regular_file()) one(e.path());
    }
  } else {
    one(p);
  }
  return n;
}

}  // namespace

// A failed check aborts. On Windows a debug build would then open a modal "abort() has been
// called" dialog and hang CI or a desktop run until someone clicks it: send every CRT report
// to stderr and skip the abort message box and Windows Error Reporting instead.
void neverOpenDialogs() {
#if defined(_WIN32)
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#if defined(_DEBUG)  // the report functions are empty macros outside the debug CRT
  for (int type : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
    _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
  }
#endif
#endif
}

int main(int argc, char** argv) {
  neverOpenDialogs();
  std::uint64_t iterations = 200'000;
  std::size_t files = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--iterations" && i + 1 < argc) {
      iterations = std::strtoull(argv[++i], nullptr, 10);
    } else {
      files += replayPath(arg);
    }
  }

  const auto base = seeds();
  for (const auto& s : base) run(s);  // seeds and corpus files leave g_mpt_fuzz_case unset
  mpt::net::sim::SimRng rng(20261215);
  for (std::uint64_t i = 0; i < iterations; ++i) {
    // Mutations stack on earlier mutations a third of the time, to reach deeper states.
    Bytes b = mutate(base[rng.below(base.size())], rng);
    if (rng.below(3) == 0) b = mutate(b, rng);
    g_mpt_fuzz_case = i;
    run(b);
  }
  std::printf("fuzz replay: %zu corpus files, %zu seeds, %llu mutations, no failures\n", files, base.size(),
              static_cast<unsigned long long>(iterations));
  return 0;
}
