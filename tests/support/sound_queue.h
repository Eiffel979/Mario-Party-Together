#pragma once

// A model of AudioOut and its device for an online game's sound, in simulated microseconds: push()
// decides as AudioOut::push(chunk, true) does, with the shell's own policy (audio_queue.h), and the
// device pulls 10 ms at a time at the speed the policy asks for.

#include <algorithm>
#include <cstdint>

#include "audio_queue.h"

namespace mpt::test {

struct SoundQueue {
  static constexpr std::uint32_t kRate = 32000;
  static constexpr std::uint8_t kChannels = 2;
  static constexpr std::uint64_t kFrameBytes = 4;
  static constexpr std::uint64_t kPullUs = 10'000;
  // SDL holds the last 7 frames back while it resamples, as it does here: no device runs at 32 kHz.
  static constexpr std::uint64_t kHeldBack = 7 * kFrameBytes;

  bool slows_down = true;   // false: as before #201
  std::int64_t device_ppm = 0;  // positive: the device's clock is fast, so it takes more

  std::uint64_t queued = 0;  // bytes
  std::uint32_t speed = shell::audio_queue::kNormalSpeed;
  std::uint64_t refills = 0;    // silence put in after the start: a gap of up to the pre-buffer
  std::uint64_t underruns = 0;  // transitions into a pull that the queue could not fill
  std::uint64_t drops = 0;
  std::uint64_t speed_changes = 0;
  std::uint64_t lowest = UINT64_MAX;  // bytes queued at a push, the first aside

  static std::uint32_t ms(std::uint64_t bytes) { return static_cast<std::uint32_t>(bytes / kFrameBytes * 1000 / kRate); }

  void advance_to(std::uint64_t now_us) {
    for (; next_pull_us_ <= now_us; next_pull_us_ += kPullUs) {
      if (!armed_) continue;
      // Input frames in one pull, with the fraction carried over.
      constexpr std::uint64_t kUnit = 1000ull * 1'000'000ull;
      carry_ += kRate * kPullUs / 1'000'000 * speed * static_cast<std::uint64_t>(1'000'000 + device_ppm);
      const std::uint64_t want = carry_ / kUnit * kFrameBytes;
      carry_ %= kUnit;
      const std::uint64_t available = queued - std::min(queued, kHeldBack);
      const bool deficit = available < want;
      if (deficit && !in_deficit_) ++underruns;
      in_deficit_ = deficit;
      queued -= std::min(available, want);
    }
  }

  // One game frame's sound.
  void push(std::uint64_t frame_us = 16'667) {
    namespace aq = shell::audio_queue;
    if (armed_) lowest = std::min(lowest, queued);
    const aq::Plan plan = aq::plan_push(queued, kRate, kChannels, aq::keeps_depth(queued, kRate, kChannels, armed_, true));
    if (slows_down) {
      const std::uint32_t next = aq::next_speed(queued + plan.silence_bytes, kRate, kChannels, speed);
      speed_changes += next != speed ? 1 : 0;
      speed = next;
    }
    if (plan.drop) {
      ++drops;
      return;
    }
    if (armed_ && plan.silence_bytes > 0) ++refills;
    made_ += kRate * frame_us;
    queued += plan.silence_bytes + made_ / 1'000'000 * kFrameBytes;
    made_ %= 1'000'000;
    armed_ = true;
  }

 private:
  bool armed_ = false;
  bool in_deficit_ = false;
  std::uint64_t next_pull_us_ = 0;
  std::uint64_t carry_ = 0;
  std::uint64_t made_ = 0;
};

}  // namespace mpt::test
