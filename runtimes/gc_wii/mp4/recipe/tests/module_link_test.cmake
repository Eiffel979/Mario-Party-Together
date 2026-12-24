# check_module_link.cmake accepts a link that reads only files built here, Dawn's and the toolchain
# libraries the build ID hashed, and refuses every other input, however the command line named it
# (ADR 0009, P2-21 amendment items 7 and 8). A fake linker prints lld-link's /verbose "Reading" lines;
# every file is synthetic.
#   cmake -DCHECK=<mp4/tools/check_module_link.cmake> -DWORK=<scratch dir> -P module_link_test.cmake
cmake_minimum_required(VERSION 3.25)
file(REMOVE_RECURSE "${WORK}")
set(_build "${WORK}/build dir")
set(_dawn "${WORK}/dawn")
set(_msvc "${WORK}/MSVC/14.51.36231/lib/x64")
set(_other_msvc "${WORK}/other update/14.51.36231/lib/x64")
set(_vcpkg "${WORK}/vcpkg")
foreach(_d "${_build}/obj" "${_dawn}/lib" "${_msvc}" "${_other_msvc}" "${_vcpkg}/installed/x64-windows/lib"
           "${_vcpkg}/packages/sdl3_x64-windows/lib" "${WORK}/a library folder with a long name")
  file(MAKE_DIRECTORY "${_d}")
endforeach()
file(WRITE "${_build}/obj/a.obj" "object\n")
file(WRITE "${_build}/obj/absl_base.lib" "own archive\n")
file(WRITE "${_dawn}/lib/webgpu_dawn.lib" "dawn\n")
file(WRITE "${_msvc}/msvcrt.lib" "crt 36244\n")
file(WRITE "${_other_msvc}/msvcrt.lib" "crt 36254\n")
file(WRITE "${_vcpkg}/installed/x64-windows/lib/SDL3.lib" "vcpkg\n")
file(WRITE "${_vcpkg}/packages/sdl3_x64-windows/lib/SDL3.obj" "vcpkg\n")
file(WRITE "${_vcpkg}/installed/x64-windows/lib/libz.a" "vcpkg\n")
file(WRITE "${WORK}/a library folder with a long name/x.lib" "elsewhere\n")
file(SHA256 "${_msvc}/msvcrt.lib" _crt_hash)
file(WRITE "${WORK}/record.txt" "allow ${_build}\nallow ${_dawn}\nlib ${_msvc}/msvcrt.lib=${_crt_hash}\n")
file(WRITE "${WORK}/fake_link.cmake" [=[
string(REPLACE "|" ";" _reads "$ENV{FAKE_READS}")
foreach(_r IN LISTS _reads)
  message("lld-link: Reading ${_r}")
endforeach()
message("lld-link: Directives: obj/a.obj: /DEFAULTLIB:msvcrt.lib")
if("$ENV{FAKE_RC}" AND NOT "$ENV{FAKE_RC}" STREQUAL "0")
  cmake_language(EXIT $ENV{FAKE_RC})
endif()
]=])

set(_failures 0)
function(run_check what expect)
  cmake_parse_arguments(PARSE_ARGV 2 A "" "RC;SAYS" "READS")
  list(JOIN A_READS "|" _reads)
  set(ENV{FAKE_READS} "${_reads}")
  set(ENV{FAKE_RC} "${A_RC}")
  execute_process(COMMAND "${CMAKE_COMMAND}" "-DRECORD=${WORK}/record.txt" "-DLOG=${WORK}/link.log"
                          -P "${CHECK}" -- "${CMAKE_COMMAND}" -P "${WORK}/fake_link.cmake"
                          /LIBPATH:x /DEFAULTLIB:y.lib /WHOLEARCHIVE:z.lib @link.rsp
                  WORKING_DIRECTORY "${_build}" RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  set(_ok TRUE)
  if(expect STREQUAL "pass" AND NOT _rc EQUAL 0)
    set(_ok FALSE)
  elseif(expect STREQUAL "fail" AND _rc EQUAL 0)
    set(_ok FALSE)
  elseif(A_SAYS)
    string(FIND "${_out}${_err}" "${A_SAYS}" _at)
    if(_at LESS 0)
      set(_ok FALSE)
    endif()
  endif()
  if(_ok)
    message(STATUS "module_link_test: ${what}: ${expect}")
  else()
    message(SEND_ERROR "module_link_test: FAILED: ${what}: expected ${expect}, got ${_rc}:\n${_out}${_err}")
    math(EXPR _f "${_failures} + 1")
    set(_failures ${_f} PARENT_SCOPE)
  endif()
endfunction()

string(REPLACE "/" "\\" _crt_win "${_msvc}/msvcrt.lib")
run_check("own objects and archives, Dawn, the hashed CRT" pass
  READS "obj/a.obj" "${_build}/obj/absl_base.lib" "${_dawn}/lib/webgpu_dawn.lib" "${_crt_win}"
        "msvcrt.lib(gs_support.obj)")
run_check("a vcpkg library found through /LIBPATH (vcpkg/installed)" fail
  READS "obj/a.obj" "${_vcpkg}/installed/x64-windows/lib/SDL3.lib")
run_check("an object of vcpkg/packages" fail READS "${_vcpkg}/packages/sdl3_x64-windows/lib/SDL3.obj")
run_check("an .a archive" fail READS "${_vcpkg}/installed/x64-windows/lib/libz.a")
run_check("a path leaving the build folder through .." fail
  READS "${_build}/../vcpkg/installed/x64-windows/lib/SDL3.lib")
run_check("a CRT of another update with the same folder version" fail READS "${_other_msvc}/msvcrt.lib"
  SAYS "neither built")
run_check("a failing link" fail READS "obj/a.obj" RC 3 SAYS "the link failed")
run_check("no inputs listed" fail SAYS "listed no input")

# 8.3 short names resolve to the long ones (Windows, on a volume that makes short names).
if(CMAKE_HOST_WIN32)
  file(WRITE "${WORK}/short_name.cmd" "@echo %~s1\n")
  function(short_of path out_var)
    file(TO_NATIVE_PATH "${path}" _native)
    execute_process(COMMAND cmd /c "${WORK}/short_name.cmd" "${_native}" OUTPUT_VARIABLE _s
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    string(REPLACE "\\" "/" _s "${_s}")
    set(${out_var} "${_s}" PARENT_SCOPE)
  endfunction()
  short_of("${_build}/obj/a.obj" _short_own)
  short_of("${WORK}/a library folder with a long name/x.lib" _short_other)
  string(FIND "${_short_other}" "~" _tilde)
  if(_tilde LESS 0)
    message(STATUS "module_link_test: no 8.3 names on this volume; the short-name checks are skipped")
  else()
    run_check("an own object by its 8.3 name" pass READS "${_short_own}")
    run_check("another folder's library by its 8.3 name" fail READS "${_short_other}")
  endif()
endif()

# The hashed CRT changed after the configure.
file(APPEND "${_msvc}/msvcrt.lib" "update\n")
run_check("a toolchain library changed since the configure" fail READS "${_msvc}/msvcrt.lib"
  SAYS "changed since")

if(_failures GREATER 0)
  message(FATAL_ERROR "module_link_test: ${_failures} check(s) failed")
endif()
message(STATUS "module_link_test: all checks passed")
