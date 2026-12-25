# Tests the reproducible-build compiler launcher (cmake/mpt_repro_cc.cmake) with a fake compiler:
#
#   cmake -DLAUNCHER=<runtimes/gc_wii/cmake/mpt_repro_cc.cmake> -DWORK=<scratch dir> -P mpt_repro_cc_test.cmake
#
# Checks the prefix maps for every root, the source passed relative to the deepest root holding it with
# -working-directory there, relative output paths made absolute, a compiler's failure passed on, a
# source in no root refused, SOURCE_DATE_EPOCH=0 in the compiler's environment, and a dependency file with
# spaces turned back into absolute paths.
# Needs no compiler: the "compiler" is this CMake running fake_cc.cmake, written below.
cmake_minimum_required(VERSION 3.25)
foreach(_v LAUNCHER WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "mpt_repro_cc_test: -D${_v}=... is required")
  endif()
endforeach()
# Always a folder with a space, as a user's build folder can be; CI's own path has none.
set(WORK "${WORK}/a work folder")
file(REMOVE_RECURSE "${WORK}")
set(_outer "${WORK}/repo with space")
set(_inner "${_outer}/sources/pkg")
set(_build "${WORK}/build")
file(MAKE_DIRECTORY "${_inner}/inc dir" "${_build}/obj")
file(WRITE "${_inner}/a.c" "int a;\n")
file(WRITE "${_outer}/b.c" "int b;\n")
file(WRITE "${WORK}/outside.c" "int c;\n")
file(WRITE "${WORK}/roots.cmake" "set(MPT_REPRO_ROOT_mpt \"${_outer}\")
set(MPT_REPRO_ROOT_pkg \"${_inner}\")
set(MPT_REPRO_ROOT_build \"${_build}\")
set(MPT_REPRO_ROOT_prefix0 \"${WORK}/vcpkg\")
set(MPT_REPRO_ROOT_pkg.long \"${WORK}/long spelling\")
set(MPT_REPRO_ROOT_NAMES \"mpt;pkg;build;prefix0;pkg.long\")
set(MPT_REPRO_PREFIX_HEADERS \"^SDL3/;^xxhash\\\\.h$\")
")
# The fake compiler: records its arguments, writes a gcc-style dependency file with relative entries
# (one holding a space) and an absolute one, and exits with FAKE_RC.
file(WRITE "${WORK}/fake_cc.cmake" [=[
set(_args "")
set(_mf "")
math(EXPR _last "${CMAKE_ARGC} - 1")
set(_after_p FALSE)
foreach(_i RANGE ${_last})
  set(_a "${CMAKE_ARGV${_i}}")
  if(_after_p)
    string(APPEND _args "${_a}\n")
    if(_a MATCHES "^-clang:-MF(.+)$")
      set(_mf "${CMAKE_MATCH_1}")
    endif()
  elseif(_a MATCHES "fake_cc\\.cmake$")
    set(_after_p TRUE)
  endif()
endforeach()
file(WRITE "$ENV{FAKE_LOG}" "${_args}")
file(WRITE "$ENV{FAKE_LOG}.epoch" "$ENV{SOURCE_DATE_EPOCH}")
if(_mf)
  file(WRITE "${_mf}" "obj/a.obj: a.c inc\\ dir/x.h \\\n  C:/abs/y.h $ENV{FAKE_EXTRA}\n")
endif()
if("$ENV{FAKE_RC}" AND NOT "$ENV{FAKE_RC}" STREQUAL "0")
  cmake_language(EXIT $ENV{FAKE_RC})
endif()
]=])

set(_failures 0)
macro(check cond what)
  cmake_language(EVAL CODE "if(${cond})\n set(_ok TRUE)\nelse()\n set(_ok FALSE)\nendif()")
  if(_ok)
    message(STATUS "mpt_repro_cc_test: ${what}")
  else()
    message(SEND_ERROR "mpt_repro_cc_test: FAILED: ${what}")
    math(EXPR _failures "${_failures} + 1")
  endif()
endmacro()

# Runs the launcher from the build folder, as Ninja does; sets _rc, _log and _err.
function(launch source rc)
  set(ENV{FAKE_EXTRA} "${_extra}")
  set(ENV{FAKE_LOG} "${WORK}/args.txt")
  set(ENV{FAKE_RC} "${rc}")
  file(REMOVE "${WORK}/args.txt")
  execute_process(COMMAND "${CMAKE_COMMAND}" "-DMPT_REPRO_ROOTS=${WORK}/roots.cmake" -DMPT_REPRO_TAG=0
                          -P "${LAUNCHER}" -- "${CMAKE_COMMAND}" -P "${WORK}/fake_cc.cmake"
                          /nologo -Iinclude /Foobj/a.obj /Fdobj/ -clang:-MD -clang:-MFobj/a.obj.d -- "${source}"
                  WORKING_DIRECTORY "${_build}" RESULT_VARIABLE _r ERROR_VARIABLE _e OUTPUT_QUIET)
  set(_log "")
  if(EXISTS "${WORK}/args.txt")
    file(STRINGS "${WORK}/args.txt" _log)
  endif()
  string(REGEX REPLACE "[ \r\n]+" " " _e "${_e}")  # CMake wraps its messages, at a place the path decides
  set(_rc "${_r}" PARENT_SCOPE)
  set(_err "${_e}" PARENT_SCOPE)
  set(_log "${_log}" PARENT_SCOPE)
endfunction()

# Mapping, deepest root, absolute outputs, the dependency file. The caller's own SOURCE_DATE_EPOCH must
# not reach the compiler.
set(ENV{SOURCE_DATE_EPOCH} 1234567890)
launch("${_inner}/a.c" 0)
check("_rc EQUAL 0" "a passing compile exits 0")
file(READ "${WORK}/args.txt.epoch" _epoch)
check("_epoch STREQUAL \"0\"" "the compiler runs with SOURCE_DATE_EPOCH=0")
unset(ENV{SOURCE_DATE_EPOCH})
list(FIND _log "/clang:-ffile-prefix-map=${_outer}=mpt" _m1)
list(FIND _log "/clang:-ffile-prefix-map=${_inner}=pkg" _m2)
list(FIND _log "/clang:-ffile-prefix-map=${_build}=build" _m3)
check("_m1 GREATER_EQUAL 0 AND _m2 GREATER_EQUAL 0 AND _m3 GREATER_EQUAL 0" "a prefix map for every root")
check("_m2 LESS _m1" "the deeper root's map comes first")
list(FIND _log "/clang:-working-directory=${_inner}" _wd)
list(GET _log -1 _src)
check("_wd GREATER_EQUAL 0 AND _src STREQUAL \"a.c\"" "the source is relative to the deepest root (pkg, not mpt)")
list(FIND _log "/Fo${_build}/obj/a.obj" _fo)
list(FIND _log "/Fd${_build}/obj/" _fd)
list(FIND _log "-I${_build}/include" _inc)
list(FIND _log "-clang:-MF${_build}/obj/a.obj.d" _mf)
check("_fo GREATER_EQUAL 0 AND _fd GREATER_EQUAL 0 AND _inc GREATER_EQUAL 0 AND _mf GREATER_EQUAL 0"
      "relative /Fo, /Fd, /I and -MF paths are made absolute")
file(READ "${_build}/obj/a.obj.d" _dep)
string(REPLACE " " "\\ " _inner_esc "${_inner}")
string(FIND "${_dep}" "${_inner_esc}/a.c " _d1)
string(FIND "${_dep}" "${_inner_esc}/inc\\ dir/x.h " _d2)
string(FIND "${_dep}" " C:/abs/y.h" _d3)
string(FIND "${_dep}" "obj/a.obj:" _d4)
check("_d1 GREATER_EQUAL 0 AND _d2 GREATER_EQUAL 0 AND _d3 GREATER_EQUAL 0 AND _d4 EQUAL 0"
      "the dependency file holds absolute, space-escaped paths")

# A source in the outer root only.
launch("${_outer}/b.c" 0)
list(FIND _log "/clang:-working-directory=${_outer}" _wd)
list(GET _log -1 _src)
check("_wd GREATER_EQUAL 0 AND _src STREQUAL \"b.c\"" "a source of the outer root is relative to it")

# The compiler's failure is passed on (its exit code from CMake 3.29 on).
launch("${_inner}/a.c" 3)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.29)
  check("_rc EQUAL 3" "a failing compile's exit code is passed on")
else()
  check("NOT _rc EQUAL 0" "a failing compile fails")
endif()

# A root's long spelling (registered when it was given as an 8.3 name or through "..") maps to the
# root's own name.
list(FIND _log "/clang:-ffile-prefix-map=${WORK}/long spelling=pkg" _long)
check("_long GREATER_EQUAL 0" "a root's long spelling maps to the root's name")

# Headers below a prefix root: only those whose content the build ID holds.
# FAKE_EXTRA goes into the dependency file as it is, so its paths are escaped as a compiler does.
string(REPLACE " " "\\ " _work_esc "${WORK}")
set(_extra "${_work_esc}/vcpkg/include/SDL3/SDL_stdinc.h ${_work_esc}/vcpkg/include/xxhash.h")
launch("${_inner}/a.c" 0)
check("_rc EQUAL 0" "listed vcpkg headers pass")
set(_extra "${_work_esc}/vcpkg/include/absl/base/config.h")
launch("${_inner}/a.c" 0)
string(FIND "${_err}" "absl/base/config.h" _named)
check("NOT _rc EQUAL 0 AND _named GREATER_EQUAL 0" "a header of an unlisted vcpkg port fails the compile")
set(_extra "${_work_esc}/vcpkg/share/SDL3/x.h")
launch("${_inner}/a.c" 0)
check("NOT _rc EQUAL 0" "a prefix file outside include/ fails the compile")
set(_extra "")

# A source in no root is refused before the compiler runs.
launch("${WORK}/outside.c" 0)
string(FIND "${_err}" "is in no registered root" _no_root)
check("NOT _rc EQUAL 0 AND _no_root GREATER_EQUAL 0 AND NOT _log" "a source in no root is refused")

# mpt_repro_root registers a folder given by its 8.3 short name under its long spelling too (Windows,
# on a volume that makes short names; skipped where none is made).
if(CMAKE_HOST_WIN32)
  get_filename_component(_cmake_dir "${LAUNCHER}" DIRECTORY)
  include("${_cmake_dir}/MptReproducible.cmake")
  set(_long_dir "${WORK}/a folder with a long name")
  file(MAKE_DIRECTORY "${_long_dir}")
  file(TO_NATIVE_PATH "${_long_dir}" _native)
  file(WRITE "${WORK}/short_name.cmd" "@echo %~s1\n")
  # Run by its bare name: cmd /c drops the quotes of a command that starts with a quoted path.
  execute_process(COMMAND cmd /c ".\\short_name.cmd" "${_native}" WORKING_DIRECTORY "${WORK}"
                  RESULT_VARIABLE _rc OUTPUT_VARIABLE _short ERROR_VARIABLE _err
                  OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT _rc EQUAL 0 OR _short STREQUAL "")
    message(FATAL_ERROR "mpt_repro_cc_test: the short-name helper failed (${_rc}): ${_err}")
  endif()
  string(REPLACE "\\" "/" _short "${_short}")
  string(TOLOWER "${_short}" _short_low)
  string(TOLOWER "${_long_dir}" _long_low)
  if(_short_low STREQUAL _long_low)
    message(STATUS "mpt_repro_cc_test: no 8.3 names on this volume; the short-name check is skipped")
  else()
    mpt_repro_root(short "${_short}")
    get_property(_registered GLOBAL PROPERTY MPT_REPRO_ROOTS)
    string(TOLOWER "${_registered}" _registered)
    list(FIND _registered "short=${_short_low}" _as_given)
    list(FIND _registered "short.long=${_long_low}" _as_long)
    check("_as_given GREATER_EQUAL 0 AND _as_long GREATER_EQUAL 0"
          "a root given as an 8.3 name is registered under its long spelling too")
  endif()
endif()

if(_failures GREATER 0)
  message(FATAL_ERROR "mpt_repro_cc_test: ${_failures} check(s) failed")
endif()
message(STATUS "mpt_repro_cc_test: all checks passed")
