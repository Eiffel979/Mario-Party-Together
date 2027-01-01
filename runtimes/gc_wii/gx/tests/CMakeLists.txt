# Tests for the GX layer (synthetic data only: our own display lists and textures, never game assets).
#
# Always (null renderer, no GPU):
#   gx_scenes_null              every scene runs through the front end and command processor
#   gx_scenes_null_repeat       a second process gives the same GX-side trail
#   gx_scenes_null_game_thread  the same trail with every scene drawn on an SDK game thread's arena stack
#   gx_null_fault_recovery      a fault in the middle of a draw, end_frame, a state load, and the next frame (issue #202)
#   gx_frontend_renderer_calls  only the reviewed front-end files refer to the renderer (issue #188)
#   gx_renderer_calls_detects_*  and that check fails on what it must catch
#   gx_null_golden              E10: the null GX-side trail equals golden_null.txt (pinned aurora only)
# With MPT_GX_BACKEND=dawn (needs a GPU, lavapipe or Dawn's Null adapter):
#   gx_scenes_dawn, gx_scenes_dawn_again
#   gx_null_vs_dawn             G-c: identical __gx and FIFO-stream hashes, frame by frame
#   gx_dawn_repeatable          G-e: identical images from two processes (synchronous pipelines)
#   gx_dawn_game_thread         issue #188: the same images from an SDK game thread, nothing below its stack
#   gx_dawn_fault_recovery      issue #202, with the picture compared as well
#   gx_dawn_probes              G-d: probe colours against golden_probes.txt with a tolerance
set(MPT_GX_TEST_API "automatic" CACHE STRING "GPU API for the dawn scene tests: automatic, d3d12, vulkan, d3d11, dawn_null")
option(MPT_GX_TEST_SOFTWARE_ADAPTER "Let the dawn scene tests use a software adapter (lavapipe on CI)" OFF)
set(_api_args --api ${MPT_GX_TEST_API})
if(MPT_GX_TEST_SOFTWARE_ADAPTER)
  list(APPEND _api_args --allow-software-adapter)
endif()
set(MPT_GX_TEST_GOLDEN "${CMAKE_CURRENT_SOURCE_DIR}/golden_probes.txt" CACHE FILEPATH
  "Golden probe colours for gx_dawn_probes (recorded on the reference machine, D3D12)")

find_package(xxHash CONFIG REQUIRED)
set(_out "${CMAKE_CURRENT_BINARY_DIR}/out")

function(_mpt_gx_scene_exe name renderer)
  add_executable(${name} scene_runner.cpp scenes.cpp)
  target_link_libraries(${name} PRIVATE ${renderer} mpt::gx_math_redirect xxHash::xxhash)
  target_include_directories(${name} SYSTEM PRIVATE "${MPT_GX_AURORA}/lib" "${MPT_GX_AURORA}/lib/dolphin/gx")
  target_compile_options(${name} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${MPT_GX_WARN_FLAGS}>")
  target_compile_definitions(${name} PRIVATE MPT_GX_AURORA_PINNED=$<BOOL:${MPT_GX_AURORA_PINNED}>)
endfunction()

_mpt_gx_scene_exe(mpt_gx_scenes_null mpt_gx_renderer_null)
add_test(NAME gx_scenes_null COMMAND mpt_gx_scenes_null --out "${_out}/null")
add_test(NAME gx_scenes_null_repeat COMMAND mpt_gx_scenes_null --out "${_out}/null_repeat")
add_test(NAME gx_null_repeatable
  COMMAND "${CMAKE_COMMAND}" "-DA=${_out}/null/results.txt" "-DB=${_out}/null_repeat/results.txt"
          "-DCOLUMNS=gx,stream,bytes" -P "${CMAKE_CURRENT_SOURCE_DIR}/compare_results.cmake")
set_tests_properties(gx_scenes_null gx_scenes_null_repeat PROPERTIES FIXTURES_SETUP gx_null)
set_tests_properties(gx_null_repeatable PROPERTIES FIXTURES_REQUIRED gx_null)
add_test(NAME gx_scenes_null_game_thread COMMAND mpt_gx_scenes_null --game-thread --out "${_out}/null_game")
set_tests_properties(gx_scenes_null_game_thread PROPERTIES FIXTURES_SETUP gx_null_game)
add_test(NAME gx_null_game_thread_same
  COMMAND "${CMAKE_COMMAND}" "-DA=${_out}/null/results.txt" "-DB=${_out}/null_game/results.txt"
          "-DCOLUMNS=gx,stream,bytes" -P "${CMAKE_CURRENT_SOURCE_DIR}/compare_results.cmake")
set_tests_properties(gx_null_game_thread_same PROPERTIES FIXTURES_REQUIRED "gx_null;gx_null_game")
add_test(NAME gx_null_fault_recovery COMMAND mpt_gx_scenes_null --fault-recovery --out "${_out}/null_fault")
# E10 (ruling E10-GX, docs/phases/phase-1.md section 10): the null run's gx, stream and bytes columns against
# the committed golden_null.txt, one file for every OS. It pins the GX state and command stream of our own
# synthetic scenes, so a change that moves both runs the same way still fails here. The golden is valid for
# the pinned aurora with patches/aurora applied only, so an unpinned checkout does not register it.
# Regenerate it from `mpt_gx_scenes_null --out DIR` (DIR/results.txt without the img column; see the file's
# header); that is a determinism change (SR-3 full review tier).
if(MPT_GX_AURORA_PINNED)
  add_test(NAME gx_null_golden
    COMMAND "${CMAKE_COMMAND}" "-DA=${CMAKE_CURRENT_SOURCE_DIR}/golden_null.txt" "-DB=${_out}/null/results.txt"
            "-DCOLUMNS=gx,stream,bytes" -P "${CMAKE_CURRENT_SOURCE_DIR}/compare_results.cmake")
  set_tests_properties(gx_null_golden PROPERTIES FIXTURES_REQUIRED gx_null)
else()
  message(STATUS "runtimes/gc_wii/gx: aurora is not at the pin, so gx_null_golden is not registered")
endif()

if(MPT_GX_BACKEND STREQUAL "dawn")
  # The scene runner writes PNGs (test output only; the game module links no libpng or zlib). The Clang
  # build has no vcpkg toolchain, whose zlib wrapper names vcpkg's static zlib (zs.lib, zsd.lib) for
  # FindZLIB, which FindPNG needs. Name it here; a system zlib is still found as z/zlib.
  find_library(ZLIB_LIBRARY NAMES zs z zlib zlibstatic NAMES_PER_DIR)
  find_package(PNG REQUIRED)
  _mpt_gx_scene_exe(mpt_gx_scenes mpt_gx_renderer_dawn)
  target_link_libraries(mpt_gx_scenes PRIVATE PNG::PNG)
  target_compile_definitions(mpt_gx_scenes PRIVATE MPT_GX_TEST_PNG)
  mpt_gx_copy_runtime_dlls(mpt_gx_scenes)

  add_test(NAME gx_scenes_dawn COMMAND mpt_gx_scenes ${_api_args} --png --out "${_out}/dawn")
  add_test(NAME gx_scenes_dawn_again COMMAND mpt_gx_scenes ${_api_args} --out "${_out}/dawn_again")
  set_tests_properties(gx_scenes_dawn gx_scenes_dawn_again PROPERTIES FIXTURES_SETUP gx_dawn)
  add_test(NAME gx_null_vs_dawn
    COMMAND "${CMAKE_COMMAND}" "-DA=${_out}/null/results.txt" "-DB=${_out}/dawn/results.txt"
            "-DCOLUMNS=gx,stream,bytes" -P "${CMAKE_CURRENT_SOURCE_DIR}/compare_results.cmake")
  set_tests_properties(gx_null_vs_dawn PROPERTIES FIXTURES_REQUIRED "gx_null;gx_dawn")
  add_test(NAME gx_dawn_repeatable
    COMMAND "${CMAKE_COMMAND}" "-DA=${_out}/dawn/results.txt" "-DB=${_out}/dawn_again/results.txt"
            "-DCOLUMNS=img" -P "${CMAKE_CURRENT_SOURCE_DIR}/compare_results.cmake")
  set_tests_properties(gx_dawn_repeatable PROPERTIES FIXTURES_REQUIRED gx_dawn)
  add_test(NAME gx_scenes_dawn_game_thread
    COMMAND mpt_gx_scenes ${_api_args} --game-thread --out "${_out}/dawn_game")
  set_tests_properties(gx_scenes_dawn_game_thread PROPERTIES FIXTURES_SETUP gx_dawn_game)
  add_test(NAME gx_dawn_game_thread
    COMMAND "${CMAKE_COMMAND}" "-DA=${_out}/dawn/results.txt" "-DB=${_out}/dawn_game/results.txt"
            "-DCOLUMNS=gx,stream,bytes,img" -P "${CMAKE_CURRENT_SOURCE_DIR}/compare_results.cmake")
  set_tests_properties(gx_dawn_game_thread PROPERTIES FIXTURES_REQUIRED "gx_dawn;gx_dawn_game")
  add_test(NAME gx_dawn_fault_recovery
    COMMAND mpt_gx_scenes ${_api_args} --fault-recovery --out "${_out}/dawn_fault")
  if(NOT MPT_GX_TEST_API STREQUAL "dawn_null")
    # Dawn's Null adapter does not rasterize, so it has no colours to check.
    add_test(NAME gx_dawn_probes
      COMMAND mpt_gx_scenes ${_api_args} --out "${_out}/dawn_probes" --check-probes "${MPT_GX_TEST_GOLDEN}")
  endif()
endif()

# MTX golden values (ADR 0008 section 5 condition 2, amendment after P1-13 section 4).
find_package(doctest CONFIG REQUIRED)
add_executable(mpt_gx_mtx_tests test_mtx.cpp)
target_link_libraries(mpt_gx_mtx_tests PRIVATE mpt_gx_frontend mpt::gx_math_redirect doctest::doctest)
target_compile_definitions(mpt_gx_mtx_tests PRIVATE _CRT_SECURE_NO_WARNINGS  # std::getenv, std::fopen
  MPT_GX_MTX_GOLDEN_FILE="${CMAKE_CURRENT_SOURCE_DIR}/mtx_golden.txt"
  MPT_GX_AURORA_PINNED=$<BOOL:${MPT_GX_AURORA_PINNED}>)
target_compile_options(mpt_gx_mtx_tests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${MPT_GX_WARN_FLAGS}>")
add_test(NAME gx_mtx_golden COMMAND mpt_gx_mtx_tests)

# GX front-end conformance with the Dolphin SDK, on synthetic values (aurora patches 0018 and on).
add_executable(mpt_gx_frontend_tests test_lighting.cpp test_recording.cpp)
target_include_directories(mpt_gx_frontend_tests SYSTEM PRIVATE "${MPT_GX_AURORA}/lib")
# The front end and the null renderer refer to each other. GNU ld scans each archive once, so it gets a
# rescanned group; lld-link (and MSVC's link) search every library and have no RESCAN feature.
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  set(_mpt_gx_frontend_test_libs mpt_gx_frontend mpt_gx_renderer_null)
else()
  set(_mpt_gx_frontend_test_libs "$<LINK_GROUP:RESCAN,mpt_gx_frontend,mpt_gx_renderer_null>")
endif()
target_link_libraries(mpt_gx_frontend_tests PRIVATE ${_mpt_gx_frontend_test_libs} mpt::gx_math_redirect doctest::doctest)
target_compile_options(mpt_gx_frontend_tests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${MPT_GX_WARN_FLAGS}>")
add_test(NAME gx_frontend_sdk_conformance COMMAND mpt_gx_frontend_tests)

# The front end and MTX use no host libm transcendental or fma (ADR 0008 section 5). The SDK's
# check is shared by every game-module library.
get_filename_component(_mpt_gx_cc_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
find_program(MPT_GX_NM NAMES llvm-nm nm HINTS "${_mpt_gx_cc_dir}")
if(MPT_GX_NM)
  add_test(NAME gx_frontend_no_host_math
    COMMAND "${CMAKE_COMMAND}" "-DNM=${MPT_GX_NM}" "-DFILES=$<TARGET_FILE:mpt_gx_frontend>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/../../sdk/tests/check_no_host_math.cmake")
  add_test(NAME gx_frontend_renderer_calls
    COMMAND "${CMAKE_COMMAND}" "-DNM=${MPT_GX_NM}" "-DLIBRARY=$<TARGET_FILE:mpt_gx_frontend>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_renderer_calls.cmake")
  # The check reads both ABIs' names, and finds each way of its list in a new file: expected to fail.
  foreach(_way IN ITEMS gfx gx dawn)
    string(TOUPPER "${_way}" _WAY)
    add_library(mpt_gx_renderer_call_probe_${_way} OBJECT renderer_call_probe.cpp)
    target_compile_definitions(mpt_gx_renderer_call_probe_${_way} PRIVATE MPT_PROBE_${_WAY})
    list(APPEND _renderer_probes mpt_gx_renderer_call_probe_${_way})
    add_test(NAME gx_renderer_calls_detects_${_way}
      COMMAND "${CMAKE_COMMAND}" "-DNM=${MPT_GX_NM}" "-DLIBRARY=$<TARGET_FILE:mpt_gx_frontend>"
              "-DEXTRA=$<TARGET_OBJECTS:mpt_gx_renderer_call_probe_${_way}>"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/check_renderer_calls.cmake")
    set_tests_properties(gx_renderer_calls_detects_${_way} PROPERTIES
      PASS_REGULAR_EXPRESSION "renderer_call_probe\\.cpp: ")
  endforeach()
  # The check must catch plain host calls (it was blind to __imp_ symbols once): expected to fail.
  add_library(mpt_gx_host_math_probe OBJECT host_math_probe.c)
  add_test(NAME gx_no_host_math_detects_host_calls
    COMMAND "${CMAKE_COMMAND}" "-DNM=${MPT_GX_NM}" "-DFILES=$<TARGET_OBJECTS:mpt_gx_host_math_probe>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/../../sdk/tests/check_no_host_math.cmake")
  set_tests_properties(gx_no_host_math_detects_host_calls PROPERTIES WILL_FAIL ON)
  add_custom_target(mpt_gx_probes ALL)
  add_dependencies(mpt_gx_probes mpt_gx_host_math_probe ${_renderer_probes})
elseif(MPT_REQUIRE_GX)
  message(FATAL_ERROR "runtimes/gc_wii/gx: llvm-nm/nm not found for the libm link check")
endif()
