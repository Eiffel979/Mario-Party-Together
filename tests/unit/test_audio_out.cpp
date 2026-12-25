// AudioOut on SDL's dummy device, which takes sound in real time (#201). The policy itself is tested in
// test_audio_queue.cpp without SDL; here: that SDL does what it asks for, and only in an online game.
// The device goes on while this program stands still, so nothing is expected of a single push: each loop
// goes on until it has seen what it waits for, up to a limit far above what even a busy machine needs.

#include <doctest/doctest.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "audio_out.h"

using mpt::AudioChunk;
using mpt::shell::AudioOut;

namespace {

constexpr std::uint32_t kRate = 32000;

struct DummyAudio {
  DummyAudio() {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    REQUIRE(SDL_InitSubSystem(SDL_INIT_AUDIO));
  }
  ~DummyAudio() { SDL_QuitSubSystem(SDL_INIT_AUDIO); }
};

void push_ms(AudioOut& out, std::uint32_t ms, bool online) {
  const std::vector<std::int16_t> samples(kRate * ms / 1000 * 2, 0);
  out.push(AudioChunk{kRate, 2, samples}, online);
}

// Lets the queue run down, a millisecond of sound for every five or more, until it plays slower.
bool runs_down_to_slow(AudioOut& out) {
  for (int i = 0; i < 4000; ++i) {
    push_ms(out, 1, true);
    if (out.speed_ratio() < 1.0f) return true;
    SDL_Delay(5);
  }
  return false;
}

// Fills the queue. A standstill between the two pushes can empty it again, so more than once if need be.
bool fills_up_to_normal(AudioOut& out) {
  for (int i = 0; i < 50; ++i) {
    push_ms(out, 200, true);
    push_ms(out, 1, true);  // the speed follows what is queued ahead of a push
    if (out.speed_ratio() == 1.0f) return true;
  }
  return false;
}

}  // namespace

TEST_CASE("audio out: an online game plays slower while its queue is low, and normally once it is full") {
  const DummyAudio audio;
  AudioOut out;
  push_ms(out, 16, true);
  REQUIRE(out.available());
  CHECK(out.speed_ratio() == 1.0f);
  REQUIRE(runs_down_to_slow(out));
  CHECK(out.speed_ratio() >= 0.99f);

  CHECK(fills_up_to_normal(out));

  // The end of the game (AudioOut::pause) leaves nothing behind for the next session.
  REQUIRE(runs_down_to_slow(out));
  out.pause();
  CHECK(out.speed_ratio() == 1.0f);
}

TEST_CASE("audio out: a refill in an online game is counted, the silence at its start is not") {
  // At 32 kHz SDL resamples for the device and never reports an empty queue (audio_queue.h, kDryMs).
  const DummyAudio audio;
  AudioOut out;
  push_ms(out, 16, true);
  REQUIRE(out.available());
  CHECK(out.refills() == 0);
  for (int i = 0; i < 50 && out.refills() == 0; ++i) {
    SDL_Delay(250);  // more than the pre-buffer
    push_ms(out, 1, true);
  }
  CHECK(out.refills() == 1);
}

TEST_CASE("audio out: offline sound is never slowed down, however low its queue") {
  const DummyAudio audio;
  AudioOut out;
  push_ms(out, 16, false);
  REQUIRE(out.available());
  bool normal = true;
  for (int i = 0; i < 80; ++i) {  // at least 400 ms for 80 ms of sound: it runs dry
    push_ms(out, 1, false);
    normal = normal && out.speed_ratio() == 1.0f;
    SDL_Delay(5);
  }
  CHECK(normal);
  CHECK(out.underrun_events() >= 1);
  CHECK(out.refills() == 0);
}

TEST_CASE("audio out: changing the speed does not click") {
  // A 440 Hz tone through an SDL stream of its own, pulled 10 ms at a time. A click is a step between two
  // samples larger than the tone itself makes.
  for (const int device_rate : {48000, 32000}) {
    CAPTURE(device_rate);
    const SDL_AudioSpec in{SDL_AUDIO_S16, 1, static_cast<int>(kRate)};
    const SDL_AudioSpec out{SDL_AUDIO_S16, 1, device_rate};
    SDL_AudioStream* stream = SDL_CreateAudioStream(&in, &out);
    REQUIRE(stream);
    std::vector<std::int16_t> tone(kRate * 4);
    for (std::size_t i = 0; i < tone.size(); ++i) {
      tone[i] = static_cast<std::int16_t>(std::lround(10000 * std::sin(2 * 3.14159265358979 * 440 * static_cast<double>(i) / kRate)));
    }
    REQUIRE(SDL_PutAudioStreamData(stream, tone.data(), static_cast<int>(tone.size() * 2)));
    std::vector<std::int16_t> heard;
    std::vector<std::int16_t> pull(static_cast<std::size_t>(device_rate / 100));
    constexpr float kRatios[] = {1.0f, 0.995f, 0.99f, 1.0f, 0.99f};
    for (int i = 0; i < 300; ++i) {
      if (i % 10 == 0) REQUIRE(SDL_SetAudioStreamFrequencyRatio(stream, kRatios[i / 10 % 5]));
      const int bytes = static_cast<int>(pull.size() * 2);
      REQUIRE(SDL_GetAudioStreamData(stream, pull.data(), bytes) == bytes);
      heard.insert(heard.end(), pull.begin(), pull.end());
    }
    SDL_DestroyAudioStream(stream);
    int largest = 0;
    for (std::size_t i = 1; i < heard.size(); ++i) largest = std::max(largest, std::abs(heard[i] - heard[i - 1]));
    const double steepest = 10000 * 2 * 3.14159265358979 * 440 / device_rate;
    CAPTURE(largest);
    CHECK(largest < steepest * 1.5);
  }
}
