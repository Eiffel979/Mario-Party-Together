# Issue #188: the renderer must not run on a game stack. Every way from the front end to it goes through
# mpt::gc::onHostStack (patches/aurora/0021), in four reviewed files. This fails when another front-end
# object refers to the renderer (aurora::gfx, aurora::webgpu, Dawn, SQLite), so that a new way, from a pin
# bump or a new patch, is reviewed and wrapped too.
#
#   cmake -DNM=<llvm-nm|nm> -DLIBRARY=<mpt_gx_frontend archive> -P check_renderer_calls.cmake
cmake_minimum_required(VERSION 3.25)
if(NOT NM OR NOT LIBRARY)
  message(FATAL_ERROR "usage: -DNM=<nm> -DLIBRARY=<front-end archive>")
endif()
set(_reviewed command_processor.cpp GXAurora.cpp GXFrameBuffer.cpp GXTexture.cpp)

execute_process(COMMAND "${NM}" --undefined-only "${LIBRARY}"
                OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "${NM} failed on ${LIBRARY}: ${_err}")
endif()
string(REPLACE "\r" "" _out "${_out}")
string(REPLACE ";" "?" _out "${_out}")
string(REPLACE "\n" ";" _lines "${_out}")
set(_member "")
set(_seen "")
set(_bad "")
foreach(_line IN LISTS _lines)
  if(_line MATCHES "([^/\\\\]+)\\.(obj|o):$")
    set(_member "${CMAKE_MATCH_1}")
  elseif(_line MATCHES "@(gfx|webgpu)@aurora@|_ZNK?6aurora(3gfx|6webgpu)|[ \t](__imp_)?_?(wgpu|sqlite3_)")
    list(APPEND _seen "${_member}")
    if(NOT _member IN_LIST _reviewed)
      list(APPEND _bad "${_member}: ${_line}")
    endif()
  endif()
endforeach()
if(_bad)
  list(JOIN _bad "\n  " _msg)
  message(FATAL_ERROR "front-end objects refer to the renderer outside the reviewed files; wrap the call in "
                      "mpt::gc::onHostStack and add the file here:\n  ${_msg}")
endif()
list(REMOVE_DUPLICATES _seen)
foreach(_f IN LISTS _reviewed)
  if(NOT _f IN_LIST _seen)
    message(FATAL_ERROR "${_f} refers to no renderer symbol: the check no longer reads the archive right")
  endif()
endforeach()
message(STATUS "renderer references only in: ${_seen}")
