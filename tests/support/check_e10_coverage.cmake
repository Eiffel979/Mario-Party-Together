# Phase 1 exit criterion E10 (docs/phases/phase-1.md section 4): public CI must run the SDK layer's
# synthetic tests. Most of them live in runtimes/gc_wii's Clang sub-build, which the root CTest runs as
# one test (gc_wii_sdk), so a CI log does not show which ones ran. This check fails if any E10 item
# loses its CTest test or its doctest case, and prints the E10 map on success.
#
#   cmake -DCTEST=<ctest> -DGC_WII_BIN=<runtimes/gc_wii/clang build dir> -DUNIT=<mpt_unit_tests>
#         -P check_e10_coverage.cmake
#
# A renamed test or case fails this check on purpose: update the map below in the same change, and
# keep each E10 item covered. A mapped test that is DISABLED or WILL_FAIL counts as missing.
#
# GX (ruling E10-GX, docs/phases/phase-1.md section 10, 2026-12-01): E10's "GX golden images from our own
# display lists" is covered in ci.yml by gx_null_golden. It compares the null front end's per-scene,
# per-frame GX-state hash, FIFO-stream hash and stream size (gx_scenes_null's results.txt) with the
# committed golden_null.txt on both OSes. gx_scenes_null and gx_null_repeatable are its fixture and the
# two-process check. Pixel goldens are not part of this gate: gx_dawn_probes runs locally on the
# reference machine, and gx-linux-gate.yml runs it on Linux lavapipe for information, with its null
# against Dawn check (G-c) tying the null hashes to real rendering.
# Script mode (-P) sets no policy version, so CMake 3.x leaves IN_LIST (CMP0057), empty list elements
# (CMP0007) and quoted if() arguments (CMP0054) at their OLD behaviour; CMake 4 forces them NEW. Pin the
# root project's minimum so both behave alike (ubuntu-24.04 CI runs 3.31, windows-2025 runs 4.x).
cmake_minimum_required(VERSION 3.25)

foreach(_v CTEST GC_WII_BIN UNIT)
  if(NOT DEFINED ${_v} OR "${${_v}}" STREQUAL "")
    message(FATAL_ERROR "check_e10_coverage.cmake: -D${_v} is required")
  endif()
endforeach()

# E10 item | CTest test | doctest case (empty: the CTest test itself is the check).
# "unit" is the root CTest test (mpt_unit_tests, -DUNIT); every other test is in the Clang sub-build.
set(_map
  "GX golden (E10-GX): our display lists through the null front end (fixture of gx_null_golden)|gx_scenes_null|"
  "GX golden (E10-GX): same GX state and FIFO stream in two processes|gx_null_repeatable|"
  "GX golden (E10-GX): null GX-state and FIFO-stream hashes against the committed golden_null.txt|gx_null_golden|"
  "math-library golden values|gc_sdk_unit|golden: trig outputs"
  "math-library golden values|gc_sdk_unit|golden: pow and double trig outputs"
  "math-library golden values|gc_sdk_unit|fmaf: hard rounding cases"
  "math-library golden values|gc_sdk_unit|atan2, asinf and atanf are accurate and pinned by a golden"
  "math-library golden values|gx_mtx_golden|aurora MTX matches its golden values"
  "synthetic FST extraction|unit|a synthetic disc extracts into the Dolphin layout"
  "synthetic FST extraction|unit|malformed FST structure is rejected"
  "synthetic FST extraction|gc_sdk_unit|DirectoryFileSource takes entry order and sizes from sys/fst.bin"
  "CARD over SaveMedia|gc_sdk_unit|CARD round trip through the save image, with stable serial and generation"
  "CARD over SaveMedia|gc_sdk_unit|the same card operations give byte-identical images"
  "cooperative-thread scheduling determinism|gc_sdk_unit|scheduling is deterministic: identical logs and hash trails across runs"
  "cooperative-thread scheduling determinism|gc_sdk_unit|threads run in priority order, FIFO within a priority, preempting at SDK calls"
  "virtual-time quantum and interrupt ordering|gc_sdk_unit|each time query advances virtual time by exactly one quantum"
  "virtual-time quantum and interrupt ordering|gc_sdk_unit|virtual interrupts run in deadline order, then fixed source order, then scheduling order"
  "virtual-time quantum and interrupt ordering|gc_sdk_unit|interrupts never run between SDK calls"
  "MusyX stepping on synthetic sound data|gc_musyx_unit|MusyX boots on the SDK and plays synthetic groups, a song and SFX"
  "MusyX stepping on synthetic sound data|gc_musyx_unit|MusyX renders only inside stepFrame, on AI ticks (condition b)"
  "MusyX stepping on synthetic sound data|gc_musyx_unit|null output keeps sequencer and voice state identical to real output (condition d)"
  "THP decoding of a synthetic stream we generate|gc_sdk_unit|THP video: golden output (integer IDCT, identical on every platform)"
  "THP decoding of a synthetic stream we generate|gc_sdk_unit|THP playback runs inside the frame step, with movie audio in the AI stream"
)

# The sub-build's tests and their commands.
execute_process(COMMAND "${CTEST}" --test-dir "${GC_WII_BIN}" --show-only=json-v1
                OUTPUT_VARIABLE _json RESULT_VARIABLE _rc ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "E10: cannot list the tests in ${GC_WII_BIN}: ${_err}")
endif()
set(_tests "")
string(JSON _n LENGTH "${_json}" tests)
if(_n GREATER 0)
  math(EXPR _last "${_n} - 1")
  foreach(_i RANGE ${_last})
    string(JSON _name GET "${_json}" tests ${_i} name)
    list(APPEND _tests "${_name}")
    # A test that never runs (DISABLED) or passes when it fails (WILL_FAIL) covers nothing.
    string(JSON _np ERROR_VARIABLE _noprops LENGTH "${_json}" tests ${_i} properties)
    if(NOT _noprops AND _np GREATER 0)
      math(EXPR _plast "${_np} - 1")
      foreach(_p RANGE ${_plast})
        string(JSON _pname GET "${_json}" tests ${_i} properties ${_p} name)
        if(_pname STREQUAL "DISABLED" OR _pname STREQUAL "WILL_FAIL")
          string(JSON _pvalue GET "${_json}" tests ${_i} properties ${_p} value)
          if(_pvalue)
            set(_void_${_name} "${_pname}")
          endif()
        endif()
      endforeach()
    endif()
    string(JSON _exe ERROR_VARIABLE _noexe GET "${_json}" tests ${_i} command 0)
    if(NOT _noexe)
      set(_exe_${_name} "${_exe}")
    endif()
  endforeach()
endif()
set(_exe_unit "${UNIT}")

# Each executable's doctest cases, listed once.
function(_cases test out)
  if(DEFINED _cases_${test})
    set(${out} "${_cases_${test}}" PARENT_SCOPE)
    return()
  endif()
  if(NOT DEFINED _exe_${test})
    message(FATAL_ERROR "E10: no command for test ${test}")
  endif()
  execute_process(COMMAND "${_exe_${test}}" --list-test-cases --no-colors=true
                  OUTPUT_VARIABLE _o RESULT_VARIABLE _r ERROR_VARIABLE _e)
  if(NOT _r EQUAL 0)
    message(FATAL_ERROR "E10: ${_exe_${test}} --list-test-cases failed (${_r}): ${_e}")
  endif()
  string(REPLACE "\r" "" _o "${_o}")
  # Keep the list separators literal: case names hold ';' nowhere in the map, but escape anyway.
  string(REPLACE ";" "\;" _o "${_o}")
  string(REPLACE "\n" ";" _lines "${_o}")
  set(_cases_${test} "${_lines}" PARENT_SCOPE)
  set(${out} "${_lines}" PARENT_SCOPE)
endfunction()

set(_missing "")
set(_report "")
foreach(_row IN LISTS _map)
  string(REPLACE "|" ";" _f "${_row}")
  list(GET _f 0 _item)
  list(GET _f 1 _test)
  list(LENGTH _f _nf)
  set(_case "")
  if(_nf GREATER 2)
    list(GET _f 2 _case)
  endif()
  if(NOT _test STREQUAL "unit" AND NOT _test IN_LIST _tests)
    list(APPEND _missing "${_item}: CTest test ${_test} is not registered in ${GC_WII_BIN}")
    continue()
  endif()
  if(DEFINED _void_${_test})
    list(APPEND _missing "${_item}: CTest test ${_test} is ${_void_${_test}}")
    continue()
  endif()
  if(_case STREQUAL "")
    string(APPEND _report "  ${_item}: ${_test}\n")
    continue()
  endif()
  _cases(${_test} _list)
  if(NOT _case IN_LIST _list)
    list(APPEND _missing "${_item}: ${_test} has no doctest case \"${_case}\"")
  else()
    string(APPEND _report "  ${_item}: ${_test} / ${_case}\n")
  endif()
endforeach()

if(_missing)
  string(REPLACE ";" "\n  " _m "${_missing}")
  message(FATAL_ERROR "E10 coverage is incomplete (docs/phases/phase-1.md, E10):\n  ${_m}")
endif()
list(LENGTH _map _rows)
message("E10 coverage: ${_rows} checks present\n${_report}")
