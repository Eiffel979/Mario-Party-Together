#pragma once

#include <cstdint>
#include <vector>

#include "delegating_runtime.h"

namespace mpt::test {

// FakeRuntime has no audio. Here each frame produces one frame's worth of silent 48 kHz stereo
// samples, so the shell opens a device and has something to queue. Audio is presentation only
// (ADR 0003 rule 4): no state changes.
class AudibleRuntime final : public DelegatingRuntime {
 public:
  AudioChunk audio() override {
    const FrameRate rate = inner_.frameRate();
    const std::size_t frames = rate.numerator ? 48000ull * rate.denominator / rate.numerator : 800;
    samples_.assign(frames * 2, 0);
    return AudioChunk{48000, 2, samples_};
  }

 private:
  std::vector<std::int16_t> samples_;
};

}  // namespace mpt::test
