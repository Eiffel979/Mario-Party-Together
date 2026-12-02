# MP4 hash perturbation, the input half of E4 (dump lane, manual and local only; docs/titles/mp4.md
# section 20, "E4 evidence"). Changing the seed, or flipping one input bit at frame N, must change the
# state_hash trail at the first checkpoint after N, and nothing may change before it.
#
#   cmake -DLANE=<mpt_dump_lane> -DMODE=seed|input [-DFRAMES=3000] [-DEVERY=1] [-DAT=150;997;2400]
#         [-DBUTTON=a] -P hash_perturbation.cmake
#
# Every run is `--boot mp4 --frames FRAMES --every EVERY` in its own process.
#  - MODE=seed: seed 1 against seed 2. The first checkpoint must already differ (N = 0: the seed is
#    an input from the first frame on).
#  - MODE=input: for each N in AT, seed 1 with BUTTON held on player 1 for the one frame N
#    (`--press BUTTON@N+1`) against the same run with the press after the last frame
#    (`--press BUTTON@<FRAMES + 1000>+1`, so player 1 is connected in both). The trails must be equal
#    at every checkpoint up to frame N and differ at the first checkpoint after N.
# A checkpoint line `frame K hash H` is the state after K steps; the press at frame N is in step N + 1.
# Skipped without MPT_DUMP_DIR, or when the lane reports the skip code (77).
cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED ENV{MPT_DUMP_DIR} OR "$ENV{MPT_DUMP_DIR}" STREQUAL "")
  message("SKIPPED: MPT_DUMP_DIR is not set")
  return()
endif()
if(NOT DEFINED LANE OR NOT EXISTS "${LANE}")
  message(FATAL_ERROR "hash perturbation: LANE is not an existing mpt_dump_lane")
endif()
if(NOT DEFINED FRAMES)
  set(FRAMES 3000)
endif()
if(NOT DEFINED EVERY)
  set(EVERY 1)
endif()
if(NOT DEFINED AT)
  set(AT 150 997 2400)
endif()
if(NOT DEFINED BUTTON)
  set(BUTTON a)
endif()

# Runs the lane and returns its trail as a list of "K=H" items.
function(_trail out)
  execute_process(COMMAND "${LANE}" --boot mp4 --frames ${FRAMES} --every ${EVERY} ${ARGN}
                  RESULT_VARIABLE _code OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(_code EQUAL 77)
    message("SKIPPED: the lane skipped (77)")
    set(${out} "SKIPPED" PARENT_SCOPE)
    return()
  endif()
  if(NOT _code EQUAL 0)
    message(FATAL_ERROR "hash perturbation: `${ARGN}` exited ${_code}\n${_out}\n${_err}")
  endif()
  string(REGEX MATCHALL "frame [0-9]+ hash [0-9a-f]+" _lines "${_out}")
  set(_trail "")
  foreach(_l IN LISTS _lines)
    string(REGEX REPLACE "frame ([0-9]+) hash ([0-9a-f]+)" "\\1=\\2" _item "${_l}")
    list(APPEND _trail "${_item}")
  endforeach()
  if(_trail STREQUAL "")
    message(FATAL_ERROR "hash perturbation: `${ARGN}` printed no trail")
  endif()
  set(${out} "${_trail}" PARENT_SCOPE)
endfunction()

# Compares two trails: the checkpoints up to `upto` must be equal, the first one after it must differ.
function(_compare label a b upto)
  list(LENGTH a _n)
  list(LENGTH b _m)
  if(NOT _n EQUAL _m)
    message(FATAL_ERROR "hash perturbation: ${label}: ${_n} against ${_m} checkpoints")
  endif()
  set(_first_after "")
  math(EXPR _last "${_n} - 1")
  foreach(_i RANGE ${_last})
    list(GET a ${_i} _x)
    list(GET b ${_i} _y)
    string(REGEX REPLACE "=.*" "" _k "${_x}")
    if(_k LESS_EQUAL upto)
      if(NOT _x STREQUAL _y)
        message(FATAL_ERROR "hash perturbation: ${label}: the trails differ at frame ${_k}, before the change (${_x} against ${_y})")
      endif()
    elseif(_first_after STREQUAL "")
      set(_first_after "${_k}")
      if(_x STREQUAL _y)
        message(FATAL_ERROR "hash perturbation: ${label}: the trail does not change at frame ${_k}, the first checkpoint after the change (${_x})")
      endif()
      message("hash perturbation: ${label}: equal up to frame ${upto}, differs at frame ${_k} (${_x} against ${_y})")
    endif()
  endforeach()
  if(_first_after STREQUAL "")
    message(FATAL_ERROR "hash perturbation: ${label}: no checkpoint after frame ${upto}")
  endif()
endfunction()

# Seed mode: the checkpoints up to `upto` must be equal and every one after it must differ (a seed
# that stops mattering after a few frames would pass `_compare`, which checks only the first).
function(_all_differ label a b upto)
  _compare("${label}" "${a}" "${b}" ${upto})
  set(_count 0)
  foreach(_x _y IN ZIP_LISTS a b)
    string(REGEX REPLACE "=.*" "" _k "${_x}")
    if(_k GREATER upto)
      if(_x STREQUAL _y)
        message(FATAL_ERROR "hash perturbation: ${label}: the trails are equal again at frame ${_k} (${_x})")
      endif()
      math(EXPR _count "${_count} + 1")
    endif()
  endforeach()
  message("hash perturbation: ${label}: all ${_count} checkpoints after frame ${upto} differ")
endfunction()

if(MODE STREQUAL "seed")
  _trail(_one --seed 1)
  _trail(_two --seed 2)
  if(_one STREQUAL "SKIPPED" OR _two STREQUAL "SKIPPED")
    return()
  endif()
  _all_differ("seed 1 against seed 2" "${_one}" "${_two}" 0)
elseif(MODE STREQUAL "input")
  math(EXPR _late "${FRAMES} + 1000")
  _trail(_base --seed 1 --press ${BUTTON}@${_late}+1)
  if(_base STREQUAL "SKIPPED")
    return()
  endif()
  foreach(_n IN LISTS AT)
    _trail(_flip --seed 1 --press ${BUTTON}@${_n}+1)
    _compare("${BUTTON} held at frame ${_n}" "${_base}" "${_flip}" ${_n})
  endforeach()
else()
  message(FATAL_ERROR "hash perturbation: MODE must be seed or input")
endif()
message("hash perturbation: ${MODE}: passed")
