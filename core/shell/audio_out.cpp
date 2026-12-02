#include "audio_out.h"

namespace mpt::shell {

AudioOut::~AudioOut() {
  if (stream_) SDL_DestroyAudioStream(stream_);  // also closes the device it opened
}

void AudioOut::push(const AudioChunk& chunk) {
  if (failed_ || chunk.sample_rate == 0 || chunk.channels == 0 || chunk.samples.empty()) return;

  const SDL_AudioSpec spec{SDL_AUDIO_S16, chunk.channels, static_cast<int>(chunk.sample_rate)};
  if (!stream_) {
    stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!stream_) {
      failed_ = true;  // no audio device: run silent
      return;
    }
    SDL_SetAudioStreamGetCallback(stream_, &AudioOut::on_get, this);
    SDL_ResumeAudioStreamDevice(stream_);
  } else if (chunk.sample_rate != rate_ || chunk.channels != channels_) {
    SDL_SetAudioStreamFormat(stream_, &spec, nullptr);
  }
  rate_ = chunk.sample_rate;
  channels_ = chunk.channels;

  const std::uint64_t bytes_per_second = static_cast<std::uint64_t>(rate_) * channels_ * 2;
  const std::uint64_t max_queued = bytes_per_second * kMaxQueuedMs / 1000;
  const int queued = SDL_GetAudioStreamQueued(stream_);
  if (queued >= 0 && static_cast<std::uint64_t>(queued) > max_queued) {
    ++drops_;  // a skip, not silence
    return;
  }

  // Start-up pre-buffer (P1-24 b): the device's first pull after a start wants a whole
  // device buffer, often more than one frame of audio, so a stream started from one chunk
  // plays silence at once and then runs with no margin. While disarmed (open, resume, or
  // after a drain), top the queue up with silence to kPrebufferMs first. Presentation
  // latency only; never game state.
  if (!armed_.load(std::memory_order_relaxed)) {
    const std::uint64_t frame_bytes = static_cast<std::uint64_t>(channels_) * 2;
    const std::uint64_t target = bytes_per_second * kPrebufferMs / 1000 / frame_bytes * frame_bytes;
    const std::uint64_t have = queued > 0 ? static_cast<std::uint64_t>(queued) : 0;
    if (have < target) {
      silence_.assign(static_cast<std::size_t>(target - have), std::byte{0});
      SDL_PutAudioStreamData(stream_, silence_.data(), static_cast<int>(silence_.size()));
    }
  }
  if (SDL_PutAudioStreamData(stream_, chunk.samples.data(), static_cast<int>(chunk.samples.size_bytes()))) arm();
}

void AudioOut::arm() {
  if (armed_.load(std::memory_order_relaxed)) return;
  // The epoch first: the callback that sees armed_ also sees the new epoch and starts
  // from "no deficit" (release/acquire on armed_).
  arm_epoch_.fetch_add(1, std::memory_order_relaxed);
  armed_.store(true, std::memory_order_release);
}

void AudioOut::pause() {
  disarm();
  if (!stream_) return;
  SDL_PauseAudioStreamDevice(stream_);
  SDL_ClearAudioStream(stream_);
}

void AudioOut::resume() {
  if (stream_) SDL_ResumeAudioStreamDevice(stream_);  // armed again by the next put
}

// SDL's audio thread, with the stream locked, on every device pull. additional_amount is
// what the pull needs beyond what the stream holds.
void SDLCALL AudioOut::on_get(void* userdata, SDL_AudioStream*, int additional_amount, int) {
  auto* self = static_cast<AudioOut*>(userdata);
  if (!self->armed_.load(std::memory_order_acquire)) {
    self->in_deficit_ = false;
    return;
  }
  const std::uint64_t epoch = self->arm_epoch_.load(std::memory_order_relaxed);
  if (epoch != self->seen_epoch_) {  // armed since the last pull: a fresh start
    self->seen_epoch_ = epoch;
    self->in_deficit_ = false;
  }
  const bool deficit = additional_amount > 0;
  if (deficit && !self->in_deficit_) self->underruns_.fetch_add(1, std::memory_order_relaxed);
  self->in_deficit_ = deficit;
}

}  // namespace mpt::shell
