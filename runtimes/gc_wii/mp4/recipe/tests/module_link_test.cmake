# check_module_link.cmake accepts a link that reads only files built here, Dawn's and the toolchain
# libraries the build ID hashed, and refuses every other input, however the command line named it
# (ADR 0009, P2-21 amendment items 7 and 8). A fake linker prints lld-link's /verbose "Reading" lines;
# every file is synthetic. Then the real lld-link links a small DLL from our own objects and archives, so
# that what it really prints is covered too (issue #191).
#   cmake -DCHECK=<mp4/tools/check_module_link.cmake> -DWORK=<scratch dir>
#         [-DCLANG_CL=<clang-cl> -DLLD_LINK=<lld-link>] -P module_link_test.cmake
cmake_minimum_required(VERSION 3.25)
# Always a folder with a space, as a user's build folder can be; CI's own path has none.
set(WORK "${WORK}/a work folder")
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
                          /LIBPATH:x /DEFAULTLIB:y.lib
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
run_check("a member of an archive that is not listed" fail READS "obj/a.obj" "fmt.lib(os.cc.obj)"
  SAYS "fmt.lib (members only")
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
    # Run by its bare name: cmd /c drops the quotes of a command that starts with a quoted path.
    execute_process(COMMAND cmd /c ".\\short_name.cmd" "${_native}" WORKING_DIRECTORY "${WORK}"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _s ERROR_VARIABLE _err OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _rc EQUAL 0 OR _s STREQUAL "")
      message(FATAL_ERROR "module_link_test: the short-name helper failed (${_rc}): ${_err}")
    endif()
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

# The real lld-link, on objects and archives made here.
if(LLD_LINK AND CLANG_CL)
  set(_real "${WORK}/real build")
  set(_far "${WORK}/far lib")
  file(MAKE_DIRECTORY "${_real}/whole" "${_far}")
  function(compile text object)
    file(WRITE "${WORK}/source.c" "${text}")
    execute_process(COMMAND "${CLANG_CL}" --target=x86_64-pc-windows-msvc /nologo /c /GS- /Zl "/Fo${object}"
                            -- "${WORK}/source.c"
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "module_link_test: ${CLANG_CL} failed: ${_out}${_err}")
    endif()
  endfunction()
  function(archive library)
    execute_process(COMMAND "${LLD_LINK}" /lib /nologo "/out:${library}" ${ARGN}
                    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "module_link_test: lld-link /lib failed: ${_out}${_err}")
    endif()
  endfunction()
  compile("int own(void);\nint start(void) { return own(); }\n" "${_real}/main.obj")
  compile("int own(void) { return 1; }\n" "${_real}/own.obj")
  compile("int extra(void) { return 2; }\n" "${_real}/extra.obj")
  compile("int far_away(void) { return 3; }\n" "${_far}/os.obj")
  archive("${_real}/own.lib" "${_real}/own.obj")
  archive("${_real}/whole/fmt.lib" "${_real}/extra.obj")
  archive("${_far}/fmt.lib" "${_far}/os.obj")
  file(TO_NATIVE_PATH "${_far}/fmt.lib" _far_native)
  string(REPLACE "\\" "\\\\" _far_c "${_far_native}")
  compile("#pragma comment(linker, \"/wholearchive:\\\"${_far_c}\\\"\")\nint d;\n" "${_real}/directive.obj")
  file(WRITE "${_real}/link.rsp" "own.lib\n/WHOLEARCHIVE:\"${_far_native}\"\n")
  file(WRITE "${_real}/own.rsp" "own.lib\n/WHOLEARCHIVE:\"${_real}/whole/fmt.lib\"\n")
  file(WRITE "${_real}/own.def" "EXPORTS\n  start\n")
  file(WRITE "${_far}/far.def" "EXPORTS\n  start\n")
  string(REPEAT "." 126 _dots)
  file(WRITE "${_far}/stub.bin" "MZ${_dots}")
  file(WRITE "${_far}/calls.txt" "start own 1\n")
  file(WRITE "${_real}/quotes.rsp" "own.lib\n/D\"EF:${_far}/far.def\"\n")
  file(WRITE "${_real}/nested.rsp" "\"@own.rsp\"\n")
  string(ASCII 239 187 191 _bom)
  file(WRITE "${_real}/bom.rsp" "${_bom}/DEF:\"${_far}/far.def\"\nown.lib\n")
  # cmd /u writes UTF-16 without a byte order mark; lld-link reads it with one.
  string(ASCII 255 254 _bom)
  file(WRITE "${_real}/utf16.rsp" "${_bom}")
  execute_process(COMMAND cmd /u /c "type own.rsp>> utf16.rsp" WORKING_DIRECTORY "${_real}" RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "module_link_test: could not write the UTF-16 response file (${_rc})")
  endif()
  file(WRITE "${WORK}/real_record.txt" "allow ${_real}\n")
  function(run_real what expect)
    cmake_parse_arguments(PARSE_ARGV 2 A "LINKER_REFUSES" "SAYS" "ARGS")
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DRECORD=${WORK}/real_record.txt" "-DLOG=${WORK}/real_link.log"
                            -P "${CHECK}" -- "${LLD_LINK}" /nologo /dll /noentry /nodefaultlib /machine:x64
                            /MANIFEST:EMBED,ID=2 /out:real.dll /export:start main.obj ${A_ARGS}
                    WORKING_DIRECTORY "${_real}" RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(FIND "${_out}${_err}" "${A_SAYS}" _at)
    string(FIND "${_out}${_err}" "the link failed" _broken)
    if(A_LINKER_REFUSES)
      math(EXPR _broken "-1 - ${_broken}")  # the linker must refuse, not the script
    endif()
    if((expect STREQUAL "pass" AND _rc EQUAL 0) OR
       (expect STREQUAL "fail" AND NOT _rc EQUAL 0 AND _at GREATER_EQUAL 0 AND _broken LESS 0))
      message(STATUS "module_link_test: lld-link: ${what}: ${expect}")
    else()
      message(SEND_ERROR "module_link_test: FAILED: lld-link: ${what}: expected ${expect}, got ${_rc}:\n${_out}${_err}")
      math(EXPR _f "${_failures} + 1")
      set(_failures ${_f} PARENT_SCOPE)
    endif()
  endfunction()
  run_real("own object and archive" pass ARGS own.lib)
  run_real("an own archive through /WHOLEARCHIVE, as the ASan build links its runtime" pass
    ARGS own.lib "/wholearchive:${_real}/whole/fmt.lib")
  run_real("the same in a response file" pass ARGS @own.rsp)
  run_real("another folder's archive" fail ARGS own.lib "${_far}/fmt.lib" SAYS "fmt.lib")
  run_real("another folder's archive through /WHOLEARCHIVE" fail
    ARGS own.lib "/WHOLEARCHIVE:${_far}/fmt.lib" SAYS "far lib")
  run_real("the same, spelled -wholearchive:" fail ARGS own.lib "-wholearchive:${_far}/fmt.lib" SAYS "far lib")
  run_real("the same in a response file" fail ARGS @link.rsp SAYS "far lib")
  run_real("the same in an object's directive" fail LINKER_REFUSES ARGS own.lib directive.obj
    SAYS "not allowed in .drectve")
  run_real("the same beside an own archive of that name" fail
    ARGS own.lib "${_real}/whole/fmt.lib" "/WHOLEARCHIVE:${_far}/fmt.lib" SAYS "far lib")
  run_real("a bare name found through /LIBPATH" fail
    ARGS own.lib "/LIBPATH:${_far}" /WHOLEARCHIVE:fmt.lib SAYS "fmt.lib")
  run_real("/WHOLEARCHIVE for every archive" fail ARGS own.lib /WHOLEARCHIVE SAYS "without a library")
  run_real("an own .def file" pass ARGS own.lib "/DEF:${_real}/own.def")
  run_real("a .def file from outside the build folder" fail ARGS own.lib "/DEF:${_far}/far.def" SAYS "far.def")
  run_real("a DOS stub from outside" fail ARGS own.lib "/STUB:${_far}/stub.bin" SAYS "stub.bin")
  run_real("a call graph from outside" fail
    ARGS own.lib "/call-graph-ordering-file:${_far}/calls.txt" SAYS "calls.txt")
  run_real("an option with quotes inside its name" fail ARGS @quotes.rsp SAYS "far.def")
  run_real("a response file in a response file" fail ARGS @nested.rsp SAYS "names another one")
  run_real("a response file with a UTF-8 byte order mark" fail ARGS @bom.rsp SAYS "not plain text")
  run_real("a response file in UTF-16" fail ARGS @utf16.rsp SAYS "not plain text")
  foreach(_var LINK _LINK_)
    set(ENV{${_var}} "/DEF:no-such-file.def")
    run_real("the ${_var} variable is not read" pass ARGS own.lib)
    unset(ENV{${_var}})
  endforeach()
else()
  message(STATUS "module_link_test: no clang-cl and lld-link given; the real-linker checks are SKIPPED")
endif()

# The hashed CRT changed after the configure.
file(APPEND "${_msvc}/msvcrt.lib" "update\n")
run_check("a toolchain library changed since the configure" fail READS "${_msvc}/msvcrt.lib"
  SAYS "changed since")

if(_failures GREATER 0)
  message(FATAL_ERROR "module_link_test: ${_failures} check(s) failed")
endif()
message(STATUS "module_link_test: all checks passed")
