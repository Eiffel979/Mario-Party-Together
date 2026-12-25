#pragma once

// Audio output (P1-06 d). Each frame's AudioChunk goes into an SDL_AudioStream in the
// runtime's own format; SDL resamples to the device (ADR 0003 rule 4: the chunk's
// sample_rate is authoritative, audio is never paced from the frame rate). Output is
// presentation only and never feeds back into the session.
//
// Underrun events (P1-24 b, for shell --stats): a get callback on SDL's audio thread sees
// each device pull. A pull the stream could not fill (additional_amount > 0) made the
// device play silence. One underrun event is one transition into such a deficit while
// armed. The shell arms output with the first put after open or after a disarm, and
// disarms it whenever a drain is expected (pause, a loop iteration that does not step,
// the session ending). Host-side diagnostics only: the counters never reach the session.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <SDL3/SDL_audio.h>

#include "audio_queue.h"
#include "mpt/core/media.h"

namespace mpt::shell {

class AudioOut {
 public:
  AudioOut() = default;
  ~AudioOut();
  AudioOut(const AudioOut&) = delete;
  AudioOut& operator=(const AudioOut&) = delete;

  // Queues one frame's samples. Opens the device on first use and follows format
  // changes. If more than kMaxQueuedMs is already queued (the host fell behind or the
  // device is slow), the chunk is dropped to keep latency bounded and counted in drops().
  // A chunk that is queued arms underrun counting.
  // `refill_when_dry`: an online game's chunks. They refill a queue that ran dry, and play slightly
  // slower while it is low (audio_queue.h, keeps_depth and next_speed).
  void push(const AudioChunk& chunk, bool refill_when_dry = false);

  // Stops output and drops what is queued (pause, stop). Disarms underrun counting. Back to normal
  // speed, so that a session after an online game starts as if there had been none.
  void pause();
  void resume();

  // A drain is expected from here on (nothing will be put): stop counting underruns
  // until the next put.
  void disarm() { armed_.store(false, std::memory_order_relaxed); }

  // False until a device is open (no audio was ever pushed, or no device could be
  // opened): the counts below mean nothing then.
  bool available() const { return stream_ != nullptr; }
  std::uint64_t underrun_events() const { return underruns_.load(std::memory_order_relaxed); }
  std::uint64_t drops() const { return drops_; }
  // Online games: times the queue was found dry while armed and refilled with kPrebufferMs of silence.
  // Not every one is an underrun event too: a queue that is just empty at a push has left no pull
  // short, but the silence is a gap all the same.
  std::uint64_t refills() const { return refills_; }
  // What SDL plays at: 1 is normal.
  float speed_ratio() const { return stream_ ? SDL_GetAudioStreamFrequencyRatio(stream_) : 1.0f; }

  // The queue policy and its latency trade-off live in audio_queue.h.
  static constexpr std::uint32_t kMaxQueuedMs = audio_queue::kMaxQueuedMs;
  // Silence queued ahead of the first chunk after open, resume or a drain.
  static constexpr std::uint32_t kPrebufferMs = audio_queue::kPrebufferMs;

 private:
  static void SDLCALL on_get(void* userdata, SDL_AudioStream* stream, int additional_amount, int total_amount);
  void arm();
  void set_speed(std::uint32_t speed);

  SDL_AudioStream* stream_ = nullptr;
  std::uint32_t rate_ = 0;
  std::uint8_t channels_ = 0;
  bool failed_ = false;
  std::uint64_t drops_ = 0;  // main thread only
  std::uint64_t refills_ = 0;  // main thread only
  std::uint32_t speed_ = audio_queue::kNormalSpeed;  // main thread only
  std::vector<std::byte> silence_;  // the pre-buffer's zeros (S16 silence is 0)

  // Shared with the audio thread.
  std::atomic<bool> armed_{false};
  std::atomic<std::uint64_t> arm_epoch_{0};  // bumped by each arm, so the callback sees a re-arm
  std::atomic<std::uint64_t> underruns_{0};
  // Audio thread only (the callback's own state, never the session's).
  std::uint64_t seen_epoch_ = 0;
  bool in_deficit_ = false;
};

}  // namespace mpt::shell
