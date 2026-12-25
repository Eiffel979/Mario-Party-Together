// P1-24 (b): the AudioOut queue policy in core/shell/audio_queue.h, on synthetic byte
// counts. E7-WARM needs a step stall of ~150 ms to be covered by what is queued.

#include <doctest/doctest.h>

#include <cstdint>
#include <initializer_list>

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

namespace {

TEST_CASE("audio queue: only an online game refills a queue that ran dry while armed") {
  CHECK(aq::keeps_depth(0, true, false));
  CHECK_FALSE(aq::keeps_depth(0, true, true));
  CHECK(aq::keeps_depth(4, true, true));  // still playing: no silence in the middle
  CHECK_FALSE(aq::keeps_depth(4, false, true));
  CHECK_FALSE(aq::keeps_depth(4, false, false));
}

// A millisecond model of the shell and the device, driven by plan_push(): the host puts
// one 16 ms chunk every 16 ms, the device pulls pull_ms every pull_ms. Underrun events are
// counted as AudioOut's callback does (one per transition into a deficit while armed;
// arming starts from no deficit).
struct QueueModel {
  static constexpr std::uint32_t kFrameMs = 16;
  std::uint32_t pull_ms = 10;

  std::uint64_t queued = 0;
  bool armed = false;
  bool in_deficit = false;
  std::uint64_t underruns = 0;
  std::uint64_t drops = 0;
  std::uint64_t now_ms = 0;

  void push() {
    const aq::Plan plan = aq::plan_push(queued, kRate, kStereo, armed);
    if (plan.drop) {
      ++drops;
      return;
    }
    queued += plan.silence_bytes + drained(kFrameMs);
    if (!armed) in_deficit = false;  // a re-arm is a fresh start
    armed = true;
  }

  void tick_device() {
    if (now_ms % pull_ms != 0) return;
    const std::uint64_t want = drained(pull_ms);
    const bool deficit = queued < want;
    queued = deficit ? 0 : queued - want;
    if (!armed) {
      in_deficit = false;
      return;
    }
    if (deficit && !in_deficit) ++underruns;
    in_deficit = deficit;
  }

  // Normal paced play for `ms`.
  void play(std::uint32_t ms) {
    for (std::uint32_t i = 0; i < ms; ++i, ++now_ms) {
      tick_device();
      if (now_ms % kFrameMs == 0) push();
    }
  }

  // One step that runs `ms` long: nothing is put meanwhile. Afterwards the pacer either
  // catches up (puts the frames it owes at once) or, past kMaxLagNs, resets and drops
  // them. Either way the stalled step's own chunk is put first, while still armed (the
  // shell pushes it before pace() runs); on a reset the shell then disarms when
  // `disarm_on_reset` (#140). The model puts that chunk and disarms with no device pull
  // in between, so it cannot show the rare second event of a slow present().
  void stall(std::uint32_t ms, bool pacer_resets, bool disarm_on_reset) {
    std::uint32_t owed = 0;
    for (std::uint32_t i = 0; i < ms; ++i, ++now_ms) {
      tick_device();
      if (now_ms % kFrameMs == 0) ++owed;
    }
    if (!pacer_resets) {
      for (std::uint32_t i = 0; i < owed; ++i) push();
    } else {
      push();  // the stalled step's chunk, still armed
      if (disarm_on_reset) armed = false;
    }
  }
};

}  // namespace

TEST_CASE("audio_queue: a 140 ms step that the pacer catches up does not underrun") {
  QueueModel m;
  m.play(2000);
  m.stall(140, false, false);
  m.play(2000);
  CHECK(m.underruns == 0);
  CHECK(m.drops == 0);
}

TEST_CASE("audio_queue: a long stall with a pacing reset costs one underrun (#140)") {
  // Whatever the device's pull size: once the stall has run the queue dry every pull is a
  // deficit (one event), and the stalled chunk is put and output disarmed with no pull in
  // between, so the reset adds none. After the refill the queue stays within one frame
  // and one pull of the 176 ms (pre-buffer plus a chunk) it was topped up to, so a 120 ms
  // spike stays covered at a 20 ms pull too (at least 140 ms queued, 6 pulls of 20 ms).
  for (const std::uint32_t pull_ms : {10u, 20u}) {
    CAPTURE(pull_ms);
    QueueModel m;
    m.pull_ms = pull_ms;
    m.play(2000);
    m.stall(608, true, true);  // e.g. another program grabbed the machine
    CHECK(m.underruns == 1);
    m.play(200);
    // Back at the pre-buffer at once, give or take one frame and one pull.
    CHECK(m.queued >= drained(aq::kPrebufferMs - QueueModel::kFrameMs - pull_ms));
    for (int i = 0; i < 5; ++i) {  // later step spikes are covered again
      m.stall(120, false, false);
      m.play(1000);
    }
    CHECK(m.underruns == 1);
    CHECK(m.drops == 0);
  }
}

TEST_CASE("audio_queue: without the disarm a pacing reset leaves the queue drained") {
  // The #140 behaviour this guards against: the stream stays armed, nothing refills the
  // queue, and later small spikes underrun too.
  QueueModel m;
  m.play(2000);
  m.stall(608, true, false);
  m.play(200);
  CHECK(m.queued < drained(aq::kPrebufferMs));
  for (int i = 0; i < 5; ++i) {
    m.stall(120, false, false);
    m.play(1000);
  }
  CHECK(m.underruns > 1);
}
