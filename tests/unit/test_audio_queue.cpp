// P1-24 (b): the AudioOut queue policy in core/shell/audio_queue.h, on synthetic byte
// counts. E7-WARM needs a step stall of ~150 ms to be covered by what is queued.

#include <doctest/doctest.h>

#include <cstdint>

#include "audio_queue.h"

namespace aq = mpt::shell::audio_queue;

namespace {

constexpr std::uint32_t kRate = 32000;
constexpr std::uint8_t kStereo = 2;
// Slack for one device pull. At most 10 ms, or the pre-buffer check below fails
// (160 >= 150 + slack).
constexpr std::uint32_t kDevicePullMs = 10;

// Bytes the device drains in `ms` of real time.
constexpr std::uint64_t drained(std::uint32_t ms) { return aq::bytes_for_ms(ms, kRate, kStereo); }

}  // namespace

TEST_CASE("audio_queue: bytes are whole S16 sample frames") {
  CHECK(aq::bytes_for_ms(1000, kRate, kStereo) == 128000);
  CHECK(aq::bytes_for_ms(1, 44100, 2) == 176);  // 44.1 frames rounds down to 44
  CHECK(aq::bytes_for_ms(7, 44100, 1) % 2 == 0);
  CHECK(aq::bytes_for_ms(10, kRate, 0) == 0);
}

TEST_CASE("audio_queue: a start tops the queue up to the pre-buffer") {
  const aq::Plan empty = aq::plan_push(0, kRate, kStereo, false);
  CHECK_FALSE(empty.drop);
  CHECK(empty.silence_bytes == drained(aq::kPrebufferMs));

  const aq::Plan partial = aq::plan_push(1000, kRate, kStereo, false);
  CHECK(partial.silence_bytes == drained(aq::kPrebufferMs) - 1000);

  // Armed: no silence is ever added, however low the queue.
  CHECK(aq::plan_push(0, kRate, kStereo, true).silence_bytes == 0);
  // Already at the target: nothing to add.
  CHECK(aq::plan_push(drained(aq::kPrebufferMs), kRate, kStereo, false).silence_bytes == 0);
}

TEST_CASE("audio_queue: the pre-buffer covers a 150 ms step plus a device pull") {
  // A 150 ms step during which nothing is put, plus one device pull of slack.
  CHECK(drained(aq::kPrebufferMs) >= drained(150) + drained(kDevicePullMs));
}

TEST_CASE("audio_queue: the steady state does not drop") {
  // Pre-buffer plus one frame (~17 ms) plus a device pull is well under the cap.
  const std::uint64_t steady = drained(aq::kPrebufferMs) + drained(17) + drained(kDevicePullMs);
  CHECK_FALSE(aq::plan_push(steady, kRate, kStereo, true).drop);
  CHECK_FALSE(aq::plan_push(drained(aq::kMaxQueuedMs), kRate, kStereo, true).drop);
  CHECK(aq::plan_push(drained(aq::kMaxQueuedMs) + 4, kRate, kStereo, true).drop);
  // A drop adds no silence either.
  CHECK(aq::plan_push(drained(aq::kMaxQueuedMs) + 4, kRate, kStereo, false).silence_bytes == 0);
}
