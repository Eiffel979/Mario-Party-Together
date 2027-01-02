find_package(doctest CONFIG REQUIRED)

add_executable(mpt_unit_tests
  unit/main.cpp
  unit/test_asset_import.cpp
  unit/test_audio_queue.cpp
  unit/test_build.cpp
  unit/test_canonical_io.cpp
  unit/test_canonical_ruleset.cpp
  unit/test_compiler.cpp
  unit/test_contract_init.cpp
  unit/test_core.cpp
  unit/test_determinism.cpp
  unit/test_determinism_harness.cpp
  unit/test_event_routing.cpp
  unit/test_dump_lane.cpp
  unit/test_dump_lane_e2.cpp
  unit/test_dump_lane_party.cpp
  unit/test_dump_lane_paths.cpp
  unit/test_dump_lane_png.cpp
  unit/test_gc_disc.cpp
  unit/test_fake_adapter.cpp
  unit/test_fake_runtime_v1.cpp
  unit/test_frame_stats.cpp
  unit/test_golden_trail.cpp
  unit/test_online_boot.cpp
  unit/test_online_game.cpp
  unit/test_replay.cpp
  unit/test_runtime_status.cpp
  unit/test_session.cpp
  unit/test_shell.cpp
  unit/test_state_hasher.cpp
)
target_link_libraries(mpt_unit_tests PRIVATE mpt::core mpt::asset_import mpt::shell_core doctest::doctest)
# canonical_io.h is internal to the ruleset codec; its tests read it directly.
target_include_directories(mpt_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/core/src")
target_compile_definitions(mpt_unit_tests PRIVATE
  MPT_KNOWN_DUMPS_JSON="${MPT_KNOWN_DUMPS_JSON}"
  MPT_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
  MPT_DOCS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../docs")
mpt_set_warnings(mpt_unit_tests)

# MP4's host side (Mp4Runtime unbooted, Mp4Adapter, the ABI header) needs no game module or dump.
if(TARGET mpt::mp4_adapter)
  target_sources(mpt_unit_tests PRIVATE unit/test_mp4_host.cpp)
  target_link_libraries(mpt_unit_tests PRIVATE mpt::mp4_adapter)
endif()

add_test(NAME unit COMMAND mpt_unit_tests)

# E10 (docs/phases/phase-1.md section 4): every synthetic SDK-layer test E10 names is registered and
# still has its doctest case. With a non-Clang root they run in the Clang sub-build (one root test,
# gc_wii_sdk); with a Clang root they are root tests. support/check_e10_coverage.cmake holds the map.
# Registered for the E10 configuration only (CI's: GX and MusyX required), so a local build without
# them is not failed for tests it cannot build.
if(NOT (MPT_REQUIRE_GX AND MPT_REQUIRE_MUSYX))
  # no E10 check
elseif(TARGET mpt_gc_wii_clang)
  set(_mpt_e10_dir "${PROJECT_BINARY_DIR}/runtimes/gc_wii/clang")
elseif(TARGET mpt_gc_sdk_tests)
  set(_mpt_e10_dir "${PROJECT_BINARY_DIR}")
endif()
if(DEFINED _mpt_e10_dir)
  add_test(NAME e10_synthetic_coverage
    COMMAND ${CMAKE_COMMAND} "-DCTEST=${CMAKE_CTEST_COMMAND}" "-DGC_WII_BIN=${_mpt_e10_dir}"
            "-DUNIT=$<TARGET_FILE:mpt_unit_tests>" -P "${CMAKE_CURRENT_SOURCE_DIR}/support/check_e10_coverage.cmake")
endif()

# Runtime conformance suite (P1-20c) against FakeRuntime and FakeAdapter, plus self-tests
# that every check catches the bug it is meant to catch. Mp4Runtime reuses the same
# checks on the dump lane (P1-16, P1-20d).
add_executable(mpt_conformance_tests
  conformance/main.cpp
  conformance/test_conformance_fake.cpp
  conformance/test_conformance_selftest.cpp
)
target_link_libraries(mpt_conformance_tests PRIVATE mpt::core doctest::doctest)
mpt_set_warnings(mpt_conformance_tests)
add_test(NAME conformance COMMAND mpt_conformance_tests)

# The MP4 host's module loader on stub modules (mp4_loader/): each stub is linked at the fixed image base
# exactly like the game module (mpt_mp4_fixed_base_link, runtimes/gc_wii/mp4/layout.cmake), so this
# checks the fixed base on Windows and Linux without game code or a dump. Its own executable, because
# the loader keeps one module per process.
if(TARGET mpt_mp4_runtime)
  include("${PROJECT_SOURCE_DIR}/runtimes/gc_wii/mp4/layout.cmake")
  # old_base: a v1.1 stub at the module base before ADR 0008's 2026-11-07 ruling. cross: a v1.1 stub
  # whose image crosses a 4 GiB boundary (linked 64 KiB below one, with a larger image).
  set(_mp4_stub_cross_base "0x5B97FFFF0000")
  foreach(_stub v11 v10 no_export old_base cross cookie game game_no_cookie)
    add_library(mpt_mp4_stub_${_stub} MODULE mp4_loader/stub_module.cpp)
    target_include_directories(mpt_mp4_stub_${_stub} PRIVATE "${PROJECT_SOURCE_DIR}/runtimes/gc_wii/mp4/include")
    set_target_properties(mpt_mp4_stub_${_stub} PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
    if(_stub STREQUAL "old_base")
      mpt_mp4_fixed_base_link(mpt_mp4_stub_${_stub} BASE 0x500000000000)
    elseif(_stub STREQUAL "cross")
      mpt_mp4_fixed_base_link(mpt_mp4_stub_${_stub} BASE ${_mp4_stub_cross_base})
    else()
      mpt_mp4_fixed_base_link(mpt_mp4_stub_${_stub})
    endif()
    mpt_set_warnings(mpt_mp4_stub_${_stub})
  endforeach()
  target_compile_definitions(mpt_mp4_stub_v11 PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_1)
  target_compile_definitions(mpt_mp4_stub_v10 PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_0)
  target_compile_definitions(mpt_mp4_stub_no_export PRIVATE MPT_STUB_NO_EXPORT)
  target_compile_definitions(mpt_mp4_stub_old_base PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_1)
  target_compile_definitions(mpt_mp4_stub_cross PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_1 MPT_STUB_BIG_IMAGE)
  # ADR 0014 rule 1: a stub with the game module's fixed cookie, for loaded_module_cookie().
  set(_mp4_stub_cookie_id "mp4-0123456789abcdef")
  target_compile_definitions(mpt_mp4_stub_cookie PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_1 MPT_STUB_FIXED_COOKIE
                             "MPT_STUB_COOKIE_ID=\"${_mp4_stub_cookie_id}\"")
  # A synthetic game behind the table, for Mp4Runtime itself; game_no_cookie has the CRT's random cookie.
  target_compile_definitions(mpt_mp4_stub_game PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_5 MPT_STUB_GAME
                             MPT_STUB_FIXED_COOKIE "MPT_STUB_COOKIE_ID=\"${_mp4_stub_cookie_id}\"")
  target_compile_definitions(mpt_mp4_stub_game_no_cookie PRIVATE MPT_STUB_API_SIZE=MPT_MP4_API_SIZE_V1_5 MPT_STUB_GAME)

  add_executable(mpt_mp4_loader_tests unit/main.cpp mp4_loader/test_module_loader.cpp mp4_loader/test_state_header.cpp
    mp4_loader/test_state_load.cpp mp4_loader/test_runtime.cpp)
  target_link_libraries(mpt_mp4_loader_tests PRIVATE mpt::mp4_runtime doctest::doctest ${CMAKE_DL_LIBS})
  target_compile_definitions(mpt_mp4_loader_tests PRIVATE
    MPT_MP4_MODULE_BASE=${MPT_MP4_MODULE_BASE}ull
    "MPT_STUB_V11=\"$<TARGET_FILE:mpt_mp4_stub_v11>\""
    "MPT_STUB_V10=\"$<TARGET_FILE:mpt_mp4_stub_v10>\""
    "MPT_STUB_NO_EXPORT=\"$<TARGET_FILE:mpt_mp4_stub_no_export>\""
    "MPT_STUB_OLD_BASE=\"$<TARGET_FILE:mpt_mp4_stub_old_base>\""
    "MPT_STUB_CROSS=\"$<TARGET_FILE:mpt_mp4_stub_cross>\""
    "MPT_STUB_COOKIE=\"$<TARGET_FILE:mpt_mp4_stub_cookie>\""
    "MPT_STUB_GAME=\"$<TARGET_FILE:mpt_mp4_stub_game>\""
    "MPT_STUB_GAME_NO_COOKIE=\"$<TARGET_FILE:mpt_mp4_stub_game_no_cookie>\""
    "MPT_STUB_COOKIE_ID=\"${_mp4_stub_cookie_id}\""
    MPT_STUB_CROSS_BASE=${_mp4_stub_cross_base}ull)
  add_dependencies(mpt_mp4_loader_tests mpt_mp4_stub_v11 mpt_mp4_stub_v10 mpt_mp4_stub_no_export
                   mpt_mp4_stub_old_base mpt_mp4_stub_cross mpt_mp4_stub_cookie
                   mpt_mp4_stub_game mpt_mp4_stub_game_no_cookie)
  mpt_set_warnings(mpt_mp4_loader_tests)
  add_test(NAME mp4_module_loader COMMAND mpt_mp4_loader_tests)
endif()

# The .mptr validator (ADR 0006) must reject a file that is not a replay.
add_test(NAME replay_check_rejects_non_replay
  COMMAND mpt_replay_check --fixture "${CMAKE_CURRENT_SOURCE_DIR}/golden/replay_v0_synthetic.mptr.hex")
set_tests_properties(replay_check_rejects_non_replay PROPERTIES PASS_REGULAR_EXPRESSION "not an \\.mptr file")

# The dump lane (P1-20d, ADR 0006): manual and local only. Skipped (exit 77) unless
# MPT_DUMP_DIR is set; see tests/dump_lane/README.md. Run it with: ctest -L dump
# It plays every real title the shell registers (P1-16), building each from the dump with asset-import.
add_executable(mpt_dump_lane dump_lane/main.cpp dump_lane/e2.h dump_lane/crash_report.h dump_lane/path_guard.h dump_lane/real_titles.h dump_lane/png.h dump_lane/watch.h dump_lane/state_trip.h
  dump_lane/supervise.h dump_lane/stack_guard.h dump_lane/expected_crash.h dump_lane/dump_lane.h dump_lane/stack_chk_fail.cpp)
target_link_libraries(mpt_dump_lane PRIVATE mpt::core mpt::asset_import mpt::shell_core)
target_compile_definitions(mpt_dump_lane PRIVATE
  MPT_REPLAYS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/replays"
  MPT_REPO_ROOT="${PROJECT_SOURCE_DIR}"
  MPT_KNOWN_DUMPS_JSON="${MPT_KNOWN_DUMPS_JSON}")
mpt_generate_title_registration(mpt_dump_lane)
if(TARGET mpt_mp4_runtime)
  target_link_libraries(mpt_dump_lane PRIVATE mpt::mp4_runtime)
  # ADR 0014 rule 10: the dump lane measures states' zstd level 3 size (state_trip.h).
  find_package(zstd CONFIG REQUIRED)
  target_link_libraries(mpt_dump_lane PRIVATE zstd::libzstd)
  target_compile_definitions(mpt_dump_lane PRIVATE MPT_DUMP_LANE_MP4)
  # The MP4 module's layout probe mode, for --layout-probe (dump_lane/layout_perturbation.cmake).
  if(DEFINED MPT_MP4_RECIPE_LAYOUT_PROBE)
    target_compile_definitions(mpt_dump_lane PRIVATE "MPT_DUMP_LANE_LAYOUT_PROBE=\"${MPT_MP4_RECIPE_LAYOUT_PROBE}\"")
  endif()
  target_link_libraries(mpt_dump_lane PRIVATE mpt::mp4_adapter)
endif()
mpt_set_warnings(mpt_dump_lane)
# Every dump-label test holds RESOURCE_LOCK mp4_build_cache: the lanes share one module build and its
# lock, so under ctest -j a second lane that starts while a build runs would fail with "Another build
# of mp4 is already running".
add_test(NAME dump_lane_replays COMMAND mpt_dump_lane)
set_tests_properties(dump_lane_replays PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_RETURN_CODE 77)
# E11's dump-gated end-to-end import (dump_lane/import_e2e.cpp): identify the MP4 dump by hash, build it
# into a fresh temp user folder, reuse the cache, rebuild after a recipe version change, and refuse a
# corrupted copy. Everything it writes is in one temp folder it deletes. Two full module builds; skipped
# (77) without MPT_DUMP_DIR or an MP4 dump.
add_executable(mpt_import_e2e dump_lane/import_e2e.cpp dump_lane/path_guard.h dump_lane/real_titles.h)
target_link_libraries(mpt_import_e2e PRIVATE mpt::core mpt::asset_import mpt::shell_core)
target_compile_definitions(mpt_import_e2e PRIVATE
  MPT_REPO_ROOT="${PROJECT_SOURCE_DIR}"
  MPT_KNOWN_DUMPS_JSON="${MPT_KNOWN_DUMPS_JSON}")
mpt_generate_title_registration(mpt_import_e2e)  # links every registered title, with its recipe
mpt_set_warnings(mpt_import_e2e)
add_test(NAME dump_lane_import_e2e COMMAND mpt_import_e2e)
set_tests_properties(dump_lane_import_e2e PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_RETURN_CODE 77 TIMEOUT 7200)
# A fresh MP4 runtime on the kept module after runtimes that link many RELs must match the first one
# from its boot-time hash on (--reboot-dirty, docs/titles/mp4.md section 11). About a minute; skipped
# (77) without MPT_DUMP_DIR.
if(TARGET mpt_mp4_runtime)
  add_test(NAME dump_lane_mp4_reboot_dirty
    COMMAND mpt_dump_lane --supervise --boot mp4 --reboot-dirty --frames 120 --every 60)
  set_tests_properties(dump_lane_mp4_reboot_dirty PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_RETURN_CODE 77 TIMEOUT 1800)
endif()
# P1-17: the full-party event test on the M4-01 autopilot replay (tests/dump_lane/README.md, "Party
# events"). The replay comes from MPT_MP4_PARTY_REPLAY or is recorded into the build cache by the first
# run, which then skips (77): the next runs verify it, each in a fresh process. The replay is never in
# the repository. Skipped (77) without MPT_DUMP_DIR.
if(TARGET mpt_mp4_runtime)
  add_test(NAME dump_lane_mp4_party_events COMMAND mpt_dump_lane --boot mp4 --party-events)
  set_tests_properties(dump_lane_mp4_party_events PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_RETURN_CODE 77 TIMEOUT 14400)
endif()
# E4, hash coverage (docs/titles/mp4.md section 20, "E4 evidence"; tests/dump_lane/README.md). Skipped
# without MPT_DUMP_DIR.
#  - coverage: every manifest area, with the deep hash as the oracle (--perturb): 9 fixed targets and 64
#    sampled bytes at each of 10 checkpoints.
#  - seed: seed 1 against seed 2 differ at every checkpoint after frame 0.
#  - input: one button bit held for one frame at frame N leaves the trail equal up to N and changes it
#    at the first checkpoint after N (N = 150, 997, 2400).
if(TARGET mpt_mp4_runtime)
  add_test(NAME mp4_hash_perturbation_coverage
    COMMAND mpt_dump_lane --boot mp4 --frames 10000 --every 1000 --perturb --perturb-samples 64)
  set_tests_properties(mp4_hash_perturbation_coverage PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_RETURN_CODE 77 TIMEOUT 1800)
  foreach(_mode seed input)
    add_test(NAME mp4_hash_perturbation_${_mode}
      COMMAND ${CMAKE_COMMAND} "-DLANE=$<TARGET_FILE:mpt_dump_lane>" -DMODE=${_mode}
              -P "${CMAKE_CURRENT_SOURCE_DIR}/dump_lane/hash_perturbation.cmake")
    set_tests_properties(mp4_hash_perturbation_${_mode} PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT 1800)
  endforeach()
endif()
# Crash reports (M4-04, dump_lane/supervise.h): --supervise debugs the lane to report /GS fail-fasts
# (DbgHelp walks the stack); on Linux the lane's own __stack_chk_fail reports, exported so the game
# module binds to it. The self-test crashes a synthetic stub module (mp4_loader/overrun_stub.cpp) and
# needs no dump. Linux runs the gs case only (av and abort are Windows supervisor paths).
# The stubs are built in crash_stubs/ (no Debug runtime checks there).
add_subdirectory(crash_stubs)
if(WIN32)
  target_link_libraries(mpt_dump_lane PRIVATE dbghelp)
else()
  target_link_options(mpt_dump_lane PRIVATE "LINKER:--export-dynamic-symbol=__stack_chk_fail")
  target_link_libraries(mpt_dump_lane PRIVATE ${CMAKE_DL_LIBS})
endif()
add_dependencies(mpt_dump_lane mpt_overrun_stub)
# The E5 module-reload check on a synthetic stub (M4-16, dump_lane/stack_guard.h): a /GS-guarded frame
# suspended on a fiber survives the module staying loaded and fails fast after a reload (new cookie).
# Windows x64 only; the stub is linked at a fixed base like the game module, so a reload maps it back.
if(TARGET mpt_guard_stub)
  add_dependencies(mpt_dump_lane mpt_guard_stub)
  add_test(NAME dump_lane_guard_reload_keep
    COMMAND mpt_dump_lane --guard-reload-selftest "$<TARGET_FILE:mpt_guard_stub>" keep)
  set_tests_properties(dump_lane_guard_reload_keep PROPERTIES TIMEOUT 60
    PASS_REGULAR_EXPRESSION "cookie [0-9a-f]+ \\(same as before\\).*the guarded function returned 63")
  add_test(NAME dump_lane_guard_reload_fails_fast
    COMMAND ${CMAKE_COMMAND} "-DLANE=$<TARGET_FILE:mpt_dump_lane>" "-DSTUB=$<TARGET_FILE:mpt_guard_stub>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/dump_lane/guard_reload_check.cmake")
  set_tests_properties(dump_lane_guard_reload_fails_fast PROPERTIES TIMEOUT 120)
endif()
set(_mpt_crash_kinds "")
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(_mpt_crash_kinds gs av abort)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_mpt_crash_kinds gs)
endif()
foreach(_kind IN LISTS _mpt_crash_kinds)
  add_test(NAME dump_lane_crash_report_${_kind}
    COMMAND ${CMAKE_COMMAND} "-DLANE=$<TARGET_FILE:mpt_dump_lane>" "-DSTUB=$<TARGET_FILE:mpt_overrun_stub>"
            -DKIND=${_kind} -P "${CMAKE_CURRENT_SOURCE_DIR}/dump_lane/crash_report_check.cmake")
  set_tests_properties(dump_lane_crash_report_${_kind} PROPERTIES TIMEOUT 120)
endforeach()
# --crash-report FILE inside the repository is refused before anything runs (path_guard.h).
add_test(NAME dump_lane_crash_report_refuses_repo_path
  COMMAND mpt_dump_lane --supervise --crash-report "${PROJECT_SOURCE_DIR}/build/mpt_crash_report_refused.txt"
          --crash-selftest "$<TARGET_FILE:mpt_overrun_stub>" gs)
set_tests_properties(dump_lane_crash_report_refuses_repo_path PROPERTIES
  PASS_REGULAR_EXPRESSION "--crash-report \\(.*\\) is inside the repository")
# The same with a name the ANSI code page cannot hold: the refusal is still printed, not a crash.
add_test(NAME dump_lane_crash_report_refuses_repo_path_non_ascii
  COMMAND mpt_dump_lane --supervise --crash-report "${PROJECT_SOURCE_DIR}/build/日本_report.txt"
          --crash-selftest "$<TARGET_FILE:mpt_overrun_stub>" gs)
set_tests_properties(dump_lane_crash_report_refuses_repo_path_non_ascii PROPERTIES
  PASS_REGULAR_EXPRESSION "--crash-report \\(.*_report\\.txt\\) is inside the repository")
# MP4 layout perturbation (dump lane): only in a host build with MPT_MP4_RECIPE_LAYOUT_PROBE set, against a
# normal build's lane named by MPT_DUMP_LANE_LAYOUT_REFERENCE. See dump_lane/layout_perturbation.cmake.
if(TARGET mpt_mp4_runtime AND DEFINED MPT_MP4_RECIPE_LAYOUT_PROBE AND NOT MPT_MP4_RECIPE_LAYOUT_PROBE STREQUAL "OFF")
  set(MPT_DUMP_LANE_LAYOUT_REFERENCE "" CACHE FILEPATH "Test only: a normal (no layout probe) build's mpt_dump_lane")
  add_test(NAME dump_lane_layout_perturbation
    COMMAND ${CMAKE_COMMAND} "-DPROBE_LANE=$<TARGET_FILE:mpt_dump_lane>" "-DREFERENCE_LANE=${MPT_DUMP_LANE_LAYOUT_REFERENCE}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/dump_lane/layout_perturbation.cmake")
  set_tests_properties(dump_lane_layout_perturbation PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT 7200)
  # The gate (ADR 0008, "Module words: a safe rule must not depend on layout", point 6): the whole party
  # to `finished` on both lanes, exit 0. Hours, not minutes: ctest -L dump -R layout_perturbation_full.
  add_test(NAME dump_lane_layout_perturbation_full
    COMMAND ${CMAKE_COMMAND} "-DPROBE_LANE=$<TARGET_FILE:mpt_dump_lane>" "-DREFERENCE_LANE=${MPT_DUMP_LANE_LAYOUT_REFERENCE}"
            -DFULL=ON -P "${CMAKE_CURRENT_SOURCE_DIR}/dump_lane/layout_perturbation.cmake")
  set_tests_properties(dump_lane_layout_perturbation_full PROPERTIES LABELS dump RESOURCE_LOCK mp4_build_cache SKIP_REGULAR_EXPRESSION "SKIPPED:" TIMEOUT 21600)
endif()

# Cross-process determinism (ADR 0002 rule 10 follow-up, P1-20b1): the same FakeRuntime run
# in separate processes must give byte-identical hash trails.
add_executable(mpt_determinism_child support/determinism_child.cpp)
target_link_libraries(mpt_determinism_child PRIVATE mpt::core)
mpt_set_warnings(mpt_determinism_child)
add_test(NAME determinism_cross_process
  COMMAND ${CMAKE_COMMAND}
    "-DCHILD=$<TARGET_FILE:mpt_determinism_child>"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/determinism_cross_process"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/support/cross_process_determinism.cmake")

# Shell smoke tests with FakeRuntime registered as mp4 through a test-only registration
# (P1-06). All headless; --user-dir keeps saves out of the real user folder.
add_executable(mpt_shell_fake shell/fake_shell_main.cpp)
target_link_libraries(mpt_shell_fake PRIVATE mpt::shell_app)
mpt_set_warnings(mpt_shell_fake)
# The fake shell looks up input profiles next to its executable, as the real shell does
# (SdlInput::profile_search_dirs). It gets a synthetic mp4 profile, never the shipped one,
# so the profile test below does not depend on input/profiles/ content.
add_custom_command(TARGET mpt_shell_fake POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/shell/profiles"
          "$<TARGET_FILE_DIR:mpt_shell_fake>/profiles"
  VERBATIM)
add_executable(mpt_make_fake_replay shell/make_fake_replay.cpp)
target_link_libraries(mpt_make_fake_replay PRIVATE mpt::shell_core mpt::asset_import)
mpt_set_warnings(mpt_make_fake_replay)

set(MPT_SHELL_TEST_DIR "${CMAKE_CURRENT_BINARY_DIR}/shell_tests")
set(MPT_SHELL_USER_DIR "${MPT_SHELL_TEST_DIR}/user")
add_test(NAME shell_fake_clean COMMAND ${CMAKE_COMMAND} -E remove_directory "${MPT_SHELL_TEST_DIR}")
set_tests_properties(shell_fake_clean PROPERTIES FIXTURES_SETUP shell_fake_dir)

# A live session records a replay.
add_test(NAME shell_fake_record
  COMMAND mpt_shell_fake --headless --title mp4 --seed 7 --frames 240 --stats
          --user-dir "${MPT_SHELL_USER_DIR}" --record "${MPT_SHELL_TEST_DIR}/live.mptr")
set_tests_properties(shell_fake_record PROPERTIES
  FIXTURES_REQUIRED shell_fake_dir FIXTURES_SETUP shell_fake_live
  PASS_REGULAR_EXPRESSION "recorded .*live\\.mptr")
# P1-24 (c), qa-lane: --stats prints the unchanged stats: line, then the E7 line. Headless
# runs have no audio, so the audio counts are n/a.
add_test(NAME shell_fake_stats_e7
  COMMAND mpt_shell_fake --headless --title mp4 --seed 7 --frames 120 --stats
          --user-dir "${MPT_SHELL_USER_DIR}" --record "${MPT_SHELL_TEST_DIR}/stats.mptr")
set_tests_properties(shell_fake_stats_e7 PROPERTIES
  FIXTURES_REQUIRED shell_fake_dir
  PASS_REGULAR_EXPRESSION "stats: 120 steps, avg [0-9.]+ us, max [0-9.]+ us, 0 pacing resets[\r\n]+stats-e7: frames 120, p99 [0-9]+ us, p99\\.9 [0-9]+ us, over-period [0-9]+, underrun-events n/a, audio-drops n/a, audio-refills n/a")
# The recorded replay plays back in the window and verifies headless.
add_test(NAME shell_fake_replay
  COMMAND mpt_shell_fake --headless --replay "${MPT_SHELL_TEST_DIR}/live.mptr" --user-dir "${MPT_SHELL_USER_DIR}")
set_tests_properties(shell_fake_replay PROPERTIES FIXTURES_REQUIRED shell_fake_live PASS_REGULAR_EXPRESSION "replay OK")
add_test(NAME shell_fake_verify_live
  COMMAND mpt_shell_fake --verify-replay "${MPT_SHELL_TEST_DIR}/live.mptr" --user-dir "${MPT_SHELL_USER_DIR}")
set_tests_properties(shell_fake_verify_live PROPERTIES FIXTURES_REQUIRED shell_fake_live PASS_REGULAR_EXPRESSION "replay OK")

# --verify-replay on a synthetic whole-party replay prints the committed golden trail.
add_test(NAME shell_fake_make_party_replay
  COMMAND mpt_make_fake_replay "${MPT_SHELL_TEST_DIR}/party.mptr")
set_tests_properties(shell_fake_make_party_replay PROPERTIES
  FIXTURES_REQUIRED shell_fake_dir FIXTURES_SETUP shell_fake_party)
add_test(NAME shell_fake_verify_golden
  COMMAND ${CMAKE_COMMAND}
    "-DSHELL=$<TARGET_FILE:mpt_shell_fake>"
    "-DREPLAY=${MPT_SHELL_TEST_DIR}/party.mptr"
    "-DGOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/golden/fake_runtime_v1_party.trail.txt"
    "-DUSER_DIR=${MPT_SHELL_USER_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/shell/verify_trail.cmake")
set_tests_properties(shell_fake_verify_golden PROPERTIES FIXTURES_REQUIRED shell_fake_party)

# M4-05: a session loads the title's input profile, and a minigame change selects that
# profile's override. The whole-party replay enters minigames; the synthetic profile has
# an override for every fake minigame. (Headless there are no devices, so the mapped
# frames cannot show the override; input/ tests cover what an override does.)
add_test(NAME shell_fake_title_profile
  COMMAND mpt_shell_fake --headless --replay "${MPT_SHELL_TEST_DIR}/party.mptr" --user-dir "${MPT_SHELL_USER_DIR}")
set_tests_properties(shell_fake_title_profile PROPERTIES
  FIXTURES_REQUIRED shell_fake_party
  PASS_REGULAR_EXPRESSION "input: .*profiles.mp4.default\\.json profile.*input: mp4\\.minigame\\.fake_[a-z]+ override.*replay OK")

# M4-06 (ADR 0006 amendment for M4-06): live sessions auto-record a replay and a
# .summary.txt. mpt_shell_fake_party's title plays the whole-party script by itself, so a
# headless live session reaches `finished`. The script also checks that playback and a
# failed start write nothing, and that --record still overrides the path.
add_executable(mpt_shell_fake_party shell/fake_shell_main.cpp)
target_compile_definitions(mpt_shell_fake_party PRIVATE MPT_SHELL_FAKE_PARTY)
target_link_libraries(mpt_shell_fake_party PRIVATE mpt::shell_app)
mpt_set_warnings(mpt_shell_fake_party)
add_test(NAME shell_fake_auto_record
  COMMAND ${CMAKE_COMMAND}
    "-DSHELL=$<TARGET_FILE:mpt_shell_fake_party>"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/shell_auto_record"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/shell/auto_record.cmake")

# The command line (parse_args is in mpt::shell_app, which mpt_unit_tests does not link).
add_executable(mpt_shell_args_tests unit/main.cpp unit/test_shell_args.cpp)
target_link_libraries(mpt_shell_args_tests PRIVATE mpt::shell_app doctest::doctest)
mpt_set_warnings(mpt_shell_args_tests)
add_test(NAME shell_args COMMAND mpt_shell_args_tests)

# Sound output on SDL's dummy device (audio_out.h is in mpt::shell_app).
add_executable(mpt_shell_audio_tests unit/main.cpp unit/test_audio_out.cpp)
target_link_libraries(mpt_shell_audio_tests PRIVATE mpt::shell_app doctest::doctest)
mpt_set_warnings(mpt_shell_audio_tests)
add_test(NAME shell_audio COMMAND mpt_shell_audio_tests)
set_tests_properties(shell_audio PROPERTIES TIMEOUT 120)

# --test-unlock-all (ADR 0008, "Test-only unlock-all sessions"). mpt_shell_fake_unlock
# registers the whole-party title with a test_unlock_all_runtime factory and, for a windowed
# run, a scripted launcher that starts the party through requestStart. The script checks that
# the factory is used and that --title and launcher sessions under the option write no
# replay, no summary and no save, each against a control run without the option. It also
# checks that a title without the factory boots normally and records nothing.
add_executable(mpt_shell_fake_unlock shell/fake_shell_main.cpp)
target_compile_definitions(mpt_shell_fake_unlock PRIVATE MPT_SHELL_FAKE_UNLOCK)
target_link_libraries(mpt_shell_fake_unlock PRIVATE mpt::shell_app)
mpt_set_warnings(mpt_shell_fake_unlock)
add_test(NAME shell_fake_test_unlock_all
  COMMAND ${CMAKE_COMMAND}
    "-DSHELL=$<TARGET_FILE:mpt_shell_fake>"
    "-DSHELL_UNLOCK=$<TARGET_FILE:mpt_shell_fake_unlock>"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/shell_unlock_all"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/shell/unlock_all.cmake")
# Online games in the real shell loop (core/shell/app.cpp): a scripted launcher hands the shell one
# side of a simulated two-PC room and plays the other side itself. A windowed run on the SDL dummy
# drivers. online_shell_main.cpp says what each scenario checks.
add_executable(mpt_shell_online shell/online_shell_main.cpp)
target_link_libraries(mpt_shell_online PRIVATE mpt::shell_app mpt::net_lobby)
mpt_set_warnings(mpt_shell_online)
foreach(scenario menu peer fail stale dropped late unqueued again offline reboot replace twice quit quit_pending)
  add_test(NAME shell_online_${scenario}
    COMMAND mpt_shell_online ${scenario} --stats --user-dir "${CMAKE_CURRENT_BINARY_DIR}/shell_online/${scenario}")
  set_tests_properties(shell_online_${scenario} PROPERTIES
    ENVIRONMENT "SDL_VIDEO_DRIVER=dummy;SDL_AUDIO_DRIVER=dummy;SDL_RENDER_DRIVER=software"
    TIMEOUT 120)
endforeach()
# Two processes over 127.0.0.1, each the real shell with a real lobby and a boot that really takes its
# time: the only test of the room helper with the real clock. lan_shell_main.cpp says what each scenario
# checks. boot15 is the only one that boots for longer than a link lives in silence.
add_executable(mpt_shell_lan shell/lan_shell_main.cpp)
target_link_libraries(mpt_shell_lan PRIVATE mpt::shell_app mpt::net_lobby)
mpt_set_warnings(mpt_shell_lan)
foreach(scenario boot3 boot15 cancel give_up quit)
  add_test(NAME shell_lan_${scenario}
    COMMAND mpt_shell_lan ${scenario} --user-dir "${CMAKE_CURRENT_BINARY_DIR}/shell_lan/${scenario}")
  set_tests_properties(shell_lan_${scenario} PROPERTIES
    ENVIRONMENT "SDL_VIDEO_DRIVER=dummy;SDL_AUDIO_DRIVER=dummy;SDL_RENDER_DRIVER=software"
    TIMEOUT 120)
endforeach()
# The second session must be heard: with the device left paused, nearly all of its chunks are dropped.
set_tests_properties(shell_online_replace PROPERTIES
  PASS_REGULAR_EXPRESSION "audio-drops [0-9][0-9]?[^0-9].*online shell: replace OK")

# Refused with --record (usage error, exit 2). --user-dir and --frames keep a regression
# that accepted it from writing to the real user dir or running without end.
add_test(NAME shell_fake_test_unlock_all_with_record
  COMMAND mpt_shell_fake --headless --title mp4 --test-unlock-all --frames 5
          --user-dir "${MPT_SHELL_TEST_DIR}/unlock_record_user" --record "${MPT_SHELL_TEST_DIR}/no.mptr")
set_tests_properties(shell_fake_test_unlock_all_with_record PROPERTIES
  FIXTURES_REQUIRED shell_fake_dir
  PASS_REGULAR_EXPRESSION "--test-unlock-all is for testing only and no replay can record it"
  FAIL_REGULAR_EXPRESSION "recording to |session: mp4")

# The shell must boot, run frames and exit cleanly without a display.
add_test(NAME shell_headless_smoke COMMAND mpt_shell --headless --frames 120)
set_tests_properties(shell_headless_smoke PROPERTIES PASS_REGULAR_EXPRESSION "exited after 120 frame")
add_test(NAME shell_version COMMAND mpt_shell --version)
set_tests_properties(shell_version PROPERTIES PASS_REGULAR_EXPRESSION "mario-party-together [0-9]+\\.[0-9]+\\.[0-9]+")

# Compliance scanner self-test (synthetic files only).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME compliance_selftest
    COMMAND Python3::Interpreter -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/compliance" -p "test_*.py")
  set_tests_properties(compliance_selftest PROPERTIES
    ENVIRONMENT "MPT_REPLAY_CHECK=$<TARGET_FILE:mpt_replay_check>")

  # The built .mptr validator accepts a valid fixture, and it and the scanner's Python port
  # (tests/compliance/mptr.py) agree on every generated case (P1-20e2). Fails, rather than
  # skips, if the tool is missing.
  add_test(NAME replay_check_agrees_with_scanner
    COMMAND Python3::Interpreter -m unittest test_mptr.ToolCrossCheckTest
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/compliance")
  set_tests_properties(replay_check_agrees_with_scanner PROPERTIES
    ENVIRONMENT "MPT_REPLAY_CHECK=$<TARGET_FILE:mpt_replay_check>;MPT_REQUIRE_REPLAY_CHECK=1")

  # The runner CI uses for the recovery model's seeds (P2-70), on a stand-in for the test program.
  add_test(NAME recovery_seeds_selftest
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/net/test_recovery_seeds.py")
endif()

# The MP4 recipe's LLVM pin is written in two places (P2-21): the configure warning's
# runtimes/gc_wii/cmake/MptClangPin.cmake and the recipe's kPinVersion/kPinRevision. Fails when they differ.
# The selftest runs the comparison on synthetic file pairs.
add_test(NAME mp4_clang_pin_in_sync
  COMMAND ${CMAKE_COMMAND}
          "-DPIN_CMAKE=${CMAKE_SOURCE_DIR}/runtimes/gc_wii/cmake/MptClangPin.cmake"
          "-DRECIPE_CPP=${CMAKE_SOURCE_DIR}/runtimes/gc_wii/mp4/recipe/src/recipe.cpp"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/support/check_clang_pin_sync.cmake")
set_tests_properties(mp4_clang_pin_in_sync PROPERTIES PASS_REGULAR_EXPRESSION "The MP4 LLVM pin agrees")
add_test(NAME mp4_clang_pin_in_sync_selftest
  COMMAND ${CMAKE_COMMAND} -DSELFTEST=ON "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/clang_pin_sync_selftest"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/support/check_clang_pin_sync.cmake")
set_tests_properties(mp4_clang_pin_in_sync_selftest PROPERTIES PASS_REGULAR_EXPRESSION "all cases as expected")
