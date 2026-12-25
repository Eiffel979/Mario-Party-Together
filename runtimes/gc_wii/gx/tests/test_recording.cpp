// What a step that faulted leaves half recorded in the front end must not reach the game a load brings back
// (mpt::gx::abandon_recording, issue #188's review). Synthetic calls only.
#include <doctest/doctest.h>

#include <dolphin/gx.h>

#include <array>
#include <memory>
#include <string>

#include "gx/fifo.hpp"  // defines its own CHECK
#include "mpt/gx/renderer.h"

namespace fifo = aurora::gx::fifo;

TEST_CASE("a load drops undrained commands, an open display list and an open GXBegin") {
  std::string error;
  auto renderer = mpt::gx::create_renderer({}, error);
  REQUIRE(renderer);
  GXInit(nullptr, 0);
  renderer->reset_for_load_state();
  DOCTEST_CHECK(fifo::get_buffer_size() == 0);

  // The step faults here: GXBegin without GXEnd, inside a display list.
  alignas(32) std::array<std::uint8_t, 256> list{};
  GXBeginDisplayList(list.data(), 256);
  GXBegin(GX_QUADS, GX_VTXFMT0, 4);
  GXPosition3f32(1.f, 2.f, 3.f);
  REQUIRE(fifo::in_display_list());
  renderer->reset_for_load_state();
  DOCTEST_CHECK_FALSE(fifo::in_display_list());
  const auto abandoned = list;

  // The next step draws into the FIFO, and starts with nothing in it.
  GXBegin(GX_POINTS, GX_VTXFMT0, 1);  // aborts if the old GXBegin is still open
  GXPosition3f32(1.f, 2.f, 3.f);
  GXEnd();
  DOCTEST_CHECK(fifo::get_buffer_size() > 0);
  DOCTEST_CHECK(list == abandoned);
  renderer->reset_for_load_state();
  DOCTEST_CHECK(fifo::get_buffer_size() == 0);
}
