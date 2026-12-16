# The pinned LLVM (P2-21; ADR 0009, amendment "exact toolchain pin"; docs/BUILDING.md, "The pinned LLVM").
# The MP4 recipe refuses any other clang when it builds the game module (runtimes/gc_wii/mp4/recipe,
# Mp4Recipe::toolchain_pin). This only warns at configure time, so a developer learns it before the first
# in-app build. Keep the two values equal to the recipe's kPinVersion and kPinRevision. Included from
# mp4/host only: runtimes/gc_wii/CMakeLists.txt is part of the module's build ID (mp4/build_id.cmake).
include_guard(GLOBAL)

set(MPT_CLANG_PIN_VERSION "22.1.3")
set(MPT_CLANG_PIN_REVISION "e9846648fd6183ee6d8cbdb4502213fcf902a211")

# mpt_check_clang_pin(<compiler path> <what>): warns when the compiler is not the pinned LLVM. An empty
# path does nothing (the recipe then looks for clang on PATH when it runs).
function(mpt_check_clang_pin compiler what)
  if(NOT compiler)
    return()
  endif()
  execute_process(COMMAND "${compiler}" --version OUTPUT_VARIABLE _out ERROR_QUIET RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0 OR NOT _out MATCHES "clang version ([0-9]+\\.[0-9]+\\.[0-9]+)")
    message(WARNING "${what}: could not read the version of ${compiler}. MP4 modules are built only with "
                    "LLVM ${MPT_CLANG_PIN_VERSION} (docs/BUILDING.md, \"The pinned LLVM\").")
    return()
  endif()
  set(_version "${CMAKE_MATCH_1}")
  # The recipe's rule (recipe.cpp, parse_clang_version): on the "clang version" line, after
  # "llvm-project" or "llvm-project.git", 7 to 40 lowercase hex characters ending the word. CMake's regex
  # has no {7,40}, so the length is checked after the match; the greedy [0-9a-f]+ takes the whole run.
  set(_revision "")
  if(_out MATCHES "clang version [0-9.]+[^\n]*llvm-project(\\.git)? ([0-9a-f]+)([^0-9a-zA-Z_]|$)")
    string(LENGTH "${CMAKE_MATCH_2}" _len)
    if(_len GREATER_EQUAL 7 AND _len LESS_EQUAL 40)
      set(_revision "${CMAKE_MATCH_2}")
    endif()
  endif()
  if(NOT _version STREQUAL MPT_CLANG_PIN_VERSION)
    message(WARNING "${what}: ${compiler} is clang ${_version}, but MP4 modules are built only with LLVM "
                    "${MPT_CLANG_PIN_VERSION}. Building MP4 from a dump will be refused until it is installed "
                    "(docs/BUILDING.md, \"The pinned LLVM\").")
    return()
  endif()
  # Same rule as the recipe's pin check: when both name a revision, the shorter is a prefix of the longer.
  if(_revision)
    string(LENGTH "${_revision}" _n)
    string(LENGTH "${MPT_CLANG_PIN_REVISION}" _m)
    if(_n GREATER _m)
      set(_n ${_m})
    endif()
    string(SUBSTRING "${_revision}" 0 ${_n} _a)
    string(SUBSTRING "${MPT_CLANG_PIN_REVISION}" 0 ${_n} _b)
    if(NOT _a STREQUAL _b)
      message(WARNING "${what}: ${compiler} is clang ${_version} from revision ${_revision}, but MP4 modules are "
                      "built only with LLVM ${MPT_CLANG_PIN_VERSION} (revision ${MPT_CLANG_PIN_REVISION}). Building "
                      "MP4 from a dump will be refused (docs/BUILDING.md, \"The pinned LLVM\").")
      return()
    endif()
  endif()
  message(STATUS "${what}: ${compiler} is the pinned LLVM ${MPT_CLANG_PIN_VERSION}")
endfunction()
