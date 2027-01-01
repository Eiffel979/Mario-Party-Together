// What a step that faulted leaves half recorded in the front end must not reach the game a load brings back
// (mpt::gx::abandon_recording, issue #188's review). Synthetic calls only.
#include <doctest/doctest.h>

#include <dolphin/gx.h>

#include <array>
#include <memory>
#include <string>

#include "gx/command_processor.hpp"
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

TEST_CASE("finish_frame cuts an open draw out of the FIFO, keeps what was before it, and drawing goes on") {
  std::string error;
  auto renderer = mpt::gx::create_renderer({}, error);
  REQUIRE(renderer);
  GXInit(nullptr, 0);
  renderer->reset_for_load_state();
  GXClearVtxDesc();
  GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
  GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
  // A whole draw first, so that no state command is pending and the sizes below are the draw's alone.
  GXBegin(GX_POINTS, GX_VTXFMT0, 1);
  GXPosition3f32(1.f, 2.f, 3.f);
  GXEnd();
  const auto before = fifo::get_buffer_size();
  REQUIRE(before > 0);

  static std::uint32_t drained = 0;
  drained = 0;
  fifo::g_processObserver = [](const std::uint8_t*, std::uint32_t size, bool) { drained += size; };
  SUBCASE("a counted draw") {
    GXBegin(GX_QUADS, GX_VTXFMT0, 4);
    GXPosition3f32(1.f, 2.f, 3.f);
  }
  SUBCASE("a draw whose first vertex is half written") {
    GXBegin(GX_QUADS, GX_VTXFMT0, 4);
    fifo::write_f32(1.f);
  }
  SUBCASE("a draw of unknown length") {
    GXBegin(GX_TRIANGLESTRIP, GX_VTXFMT0, GX_AUTO);
    GXPosition3f32(1.f, 2.f, 3.f);
  }
  SUBCASE("a draw in a display list") {
    alignas(32) static std::array<std::uint8_t, 256> list{};
    GXBeginDisplayList(list.data(), 256);
    GXBegin(GX_QUADS, GX_VTXFMT0, 4);
    GXPosition3f32(1.f, 2.f, 3.f);
    const auto recorded = list;
    mpt::gx::finish_frame(*renderer, false, nullptr);
    DOCTEST_CHECK(list == recorded);  // nothing more is written to the game's memory
  }
  mpt::gx::finish_frame(*renderer, false, nullptr);
  fifo::g_processObserver = nullptr;
  DOCTEST_CHECK(drained == before);
  DOCTEST_CHECK(fifo::get_buffer_size() == 0);
  DOCTEST_CHECK_FALSE(fifo::in_display_list());
  // The next draw is whole again, without a load in between.
  GXBegin(GX_POINTS, GX_VTXFMT0, 1);
  GXPosition3f32(1.f, 2.f, 3.f);
  GXEnd();
  DOCTEST_CHECK(fifo::get_buffer_size() > 0);
  mpt::gx::finish_frame(*renderer, true, nullptr);
  DOCTEST_CHECK(fifo::get_buffer_size() == 0);
}
