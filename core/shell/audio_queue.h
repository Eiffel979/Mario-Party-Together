#pragma once

// Output queue depth for AudioOut (P1-24 b). Pure integer arithmetic on byte counts, no
// SDL and no clock, so the policy is unit-testable. Presentation only: none of this ever
// reaches game state, replays or hashes.
//
// Why the pre-buffer is this deep (E7-WARM): the shell produces audio one frame at a
// time from the main thread, so while one step runs long nothing is put and the device
// drains the queue. A step of up to ~150 ms (board-step spikes, #114) must be covered by
// what is queued when it starts, plus one device pull of slack. The cost is the same
// amount of steady-state audio latency: audio plays kPrebufferMs behind its frame. When
// the step spikes are fixed this can come down again.
//
// The pre-buffer only covers a stall if the pacer catches up afterwards. A stall past the
// shell's kMaxLagNs (250 ms) resets pacing and drops the backlog, so nothing would refill
// the queue; the shell therefore disarms output on that reset (#140), and the next push
// tops the queue up to kPrebufferMs again. Such a stall normally costs one underrun
// event, not a run of them. The stalled step's own chunk is pushed while still armed,
// before the disarm in pace(), so a slow present() in between can occasionally count a
// second one. When the host runs slightly fast, the steady-state queue
// can creep up to the kMaxQueuedMs cap, so kPrebufferMs is the minimum delay, not the
// typical one.

#include <cstdint>

namespace mpt::shell::audio_queue {

// Queued audio below which a step stall cannot run the device dry. Topped up with
// silence ahead of the first chunk after open, resume or a drain.
inline constexpr std::uint32_t kPrebufferMs = 160;
// Above this much queued (the host ran ahead or the device clock is slow), a chunk is
// dropped to keep latency bounded. Must sit well above kPrebufferMs plus one frame and
// one device pull, or the steady state would drop.
inline constexpr std::uint32_t kMaxQueuedMs = 250;

struct Plan {
  bool drop = false;              // skip this chunk (counted as an audio drop)
  std::uint64_t silence_bytes = 0;  // put this much S16 silence before the chunk
};

// S16 bytes for `ms` of audio, rounded down to whole sample frames.
constexpr std::uint64_t bytes_for_ms(std::uint32_t ms, std::uint32_t rate, std::uint8_t channels) {
  const std::uint64_t frame_bytes = static_cast<std::uint64_t>(channels) * 2;
  if (frame_bytes == 0) return 0;
  return static_cast<std::uint64_t>(rate) * frame_bytes * ms / 1000 / frame_bytes * frame_bytes;
}

// What to do with the next chunk given what the stream already holds. `armed` is false
// after open, resume or a drain: then the queue is first topped up to the pre-buffer.
constexpr Plan plan_push(std::uint64_t queued_bytes, std::uint32_t rate, std::uint8_t channels, bool armed) {
  Plan plan;
  if (queued_bytes > bytes_for_ms(kMaxQueuedMs, rate, channels)) {
    plan.drop = true;  // a skip, not silence
    return plan;
  }
  const std::uint64_t target = bytes_for_ms(kPrebufferMs, rate, channels);
  if (!armed && queued_bytes < target) plan.silence_bytes = target - queued_bytes;
  return plan;
}

// Whether the next chunk may simply follow what is queued (plan_push's `armed`). An online game waits
// for frames without disarming, so that a drain counts as the underrun it is. `refill_when_dry` then
// brings the pre-buffer back once the queue has run empty: play resumes at one chunk a frame, and
// without it every late frame after the wait would be another gap.
//
// Dry is less than kDryMs, not 0: while SDL resamples (the device runs at another rate, or next_speed is
// not normal) it holds back the last 7 sample frames until more follow, so the count never reaches 0.
inline constexpr std::uint32_t kDryMs = 1;
constexpr bool keeps_depth(std::uint64_t queued_bytes, std::uint32_t rate, std::uint8_t channels, bool armed,
                           bool refill_when_dry) {
  return armed && !(refill_when_dry && queued_bytes < bytes_for_ms(kDryMs, rate, channels));
}

// Online games only (#201): a frame the game waited for is not caught up later (ADR 0015, amendment
// for #195), so each wait takes one frame of sound out of the queue for good. While the queue is
// low the device plays slightly slower, which wins that sound back without a gap or a click.
// Speeds are in 1/1000 of normal. The slow one is 9 cents flat and makes up one wait in 3.3 s. The
// slower one (17 cents) is for a queue that keeps falling: it wins back 1 % of real time, more than
// the 0.63 % of ticks that waited on the worst link qa measured.
inline constexpr std::uint32_t kNormalSpeed = 1000;
inline constexpr std::uint32_t kSlowSpeed = 995;
inline constexpr std::uint32_t kSlowerSpeed = 990;
// Just less than one wait below the pre-buffer, so that a single wait is made up. A device that pulls
// about 10 ms at a time does not cross it in even play. One that pulls 21 ms or more does: the speed
// then changes back and forth between normal and slow, which is not heard.
inline constexpr std::uint32_t kSlowBelowMs = 145;
inline constexpr std::uint32_t kSlowerBelowMs = 110;

// The speed to play at from this push on. `queued_bytes` is what is queued ahead of the chunk, any
// silence of its Plan included: input bytes, which SDL does not scale by the speed. Once slow, it
// stays so until the pre-buffer is back, so the speed changes at most a few times per refill.
constexpr std::uint32_t next_speed(std::uint64_t queued_bytes, std::uint32_t rate, std::uint8_t channels,
                                   std::uint32_t speed) {
  if (queued_bytes >= bytes_for_ms(kPrebufferMs, rate, channels)) return kNormalSpeed;
  if (queued_bytes < bytes_for_ms(kSlowerBelowMs, rate, channels)) return kSlowerSpeed;
  if (queued_bytes < bytes_for_ms(kSlowBelowMs, rate, channels) && speed > kSlowSpeed) return kSlowSpeed;
  return speed;
}

}  // namespace mpt::shell::audio_queue
